// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "arrangement.h"
#include "boot_files.h"
#include "drive_contents.h"
#include "drive_model.h"
#include "drive_names.h"
#include "drive_report.h"
#include "drive_texts.h"
#include "drive_view.h"
#include "files_to_copy.h"
#include "incoming.h"

#include <QAbstractItemModelTester>
#include <QDir>
#include <QFile>
#include <QLineEdit>
#include <QMimeData>
#include <QScopeGuard>
#include <QSet>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTextDocument>
#include <QUrl>

#include <algorithm>
#include <array>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <tuple>
#include <unistd.h>

using namespace Qt::StringLiterals;
using namespace tidystick;
using namespace std::string_literals;

namespace {

constexpr unsigned seed = 1;
constexpr std::uintmax_t size_on_drive = 100;
constexpr std::uintmax_t size_of_new = 50;
// A song of 100 s at 256 kbit/s (the MP3 setting by default) holds 3.2 MB.
constexpr auto song_length = std::chrono::seconds(100);
constexpr std::uintmax_t mp3_of_the_song = 3'200'000;
// Of a FLAC as long: a size that its length is true for.
constexpr std::uintmax_t size_of_a_song = 9'000'000;
constexpr std::int64_t time_of_new = 1'000'000'000;
constexpr std::int64_t time_of_top = 900'000'000;
// More than FAT's two seconds.
constexpr std::int64_t time_later = 1000;
// 1980 began then in the time zones east of London: the date a device without a clock gives.
constexpr std::int64_t time_without_clock = 315'529'200;
// A time before any that FAT holds: it reads as the first of 1980 there.
constexpr std::int64_t time_before_fat = 1'000'000;
// FAT counts time in steps of two seconds.
constexpr std::int64_t fat_time_step = 2;
// Longer than any name of a FAT drive.
constexpr qsizetype too_long_name_size = 256;
// A number, as numbering puts it before a name: two digits and a space.
constexpr qsizetype number_prefix_size = 3;

// What the drives of the running test have held so far, by first path: each file is a byte larger than the entry before
// it and time_later older, so that no two are taken for one.
QStringList& entries_on_drives() {
    static QStringList entries;
    return entries;
}

// The room of the write, as if each cluster were a byte.
PlanRoom bytes_of(const Arrangement& list) {
    return list.room({}, {}, 1);
}

std::uintmax_t size_of(const QString& file) {
    return size_on_drive + static_cast<std::uintmax_t>(entries_on_drives().indexOf(file));
}

// A drive from lines such as "album/", "album/2.mp3"; a folder comes before what is in it. A file is known by the path
// it had first: "b.mp3=album/2.mp3" is that one, moved and renamed, or its twin when both are there.
DriveContents drive(const QStringList& paths) {
    DriveContents contents;
    contents.entries.push_back({.folder = true});
    QMap<QString, int> folders{{QString(), top_entry}};
    for (const QString& line : paths) {
        const bool folder = line.endsWith(u'/');
        const QString path = folder ? line.chopped(1) : line.section(u'=', 0, 0);
        const QString first_path = line.section(u'=', -1);
        if (!entries_on_drives().contains(first_path)) {
            entries_on_drives().append(first_path);
        }
        const qsizetype slash = path.lastIndexOf(u'/');
        const int parent = folders.value(slash < 0 ? QString() : path.first(slash));
        const auto number = static_cast<int>(contents.entries.size());
        contents.entries.push_back({.name = path.sliced(slash + 1).toStdString(),
                                    .folder = folder,
                                    .size = folder ? 0 : size_of(first_path),
                                    .modified = time_of_top - time_later * entries_on_drives().indexOf(first_path),
                                    .parent = parent});
        contents.entries[static_cast<std::size_t>(parent)].children.push_back(number);
        if (folder) {
            folders.insert(path, number);
        }
    }
    return contents;
}

// NOLINTNEXTLINE(misc-no-recursion): as deep as the test's folders
QStringList listed(const Arrangement& arrangement, int folder = top_entry) {
    QStringList names;
    for (const int child : arrangement.children(folder)) {
        const bool is_folder = arrangement.entry(child).folder;
        names.append(arrangement.name(child) + (is_folder ? u"(%1)"_s.arg(listed(arrangement, child).join(u' ')) : QString()));
    }
    return names;
}

QString text(const Arrangement& arrangement) {
    return listed(arrangement).join(u' ');
}

int find(const Arrangement& arrangement, const QString& name) {
    for (const int entry : arrangement.shown_entries()) {
        if (entry != top_entry && arrangement.name(entry) == name) {
            return entry;
        }
    }
    return no_entry;
}

// Also what is not shown, such as what the trash holds.
int find_hidden(const Arrangement& arrangement, const QString& name) {
    for (std::size_t entry = 1; entry < arrangement.plan().size(); ++entry) {
        if (arrangement.name(static_cast<int>(entry)) == name) {
            return static_cast<int>(entry);
        }
    }
    return no_entry;
}

IncomingEntry file(const QString& name, int parent = -1) {
    return {.name = name, .folder = false, .path = "/from/" + name.toStdString(), .size = size_of_new, .modified = time_of_new, .parent = parent};
}

IncomingEntry folder(const QString& name, int parent = -1) {
    return {.name = name, .folder = true, .path = "/from/" + name.toStdString(), .parent = parent};
}

AudioTags track(int number, int disc = 0) {
    return {.disc = disc, .track = number};
}

QStringList marks(const Arrangement& arrangement) {
    QStringList found;
    for (const int entry : arrangement.shown_entries()) {
        if (entry != top_entry && arrangement.mark(entry) != Mark::none) {
            found.append(arrangement.name(entry) + u':' + mark_text(arrangement.mark(entry)));
        }
    }
    return found;
}

// What the write is told is whole: every entry of the drive hangs on the top folder or is marked deleted, none of them
// both, and no folder holds two names of one key.
[[nodiscard]] bool check_plan(const Arrangement& arrangement) {
    bool whole = true;
    const DrivePlan plan = arrangement.write_plan();
    std::vector<int> reached{top_entry};
    for (std::size_t next = 0; next < reached.size(); ++next) {
        std::ranges::copy(plan[static_cast<std::size_t>(reached[next])].children, std::back_inserter(reached));
        std::set<QString> keys;
        for (const int child : plan[static_cast<std::size_t>(reached[next])].children) {
            // From the plan: it holds converted copies the list has no number for.
            const QString name = QFile::decodeName(plan[static_cast<std::size_t>(child)].name.c_str());
            whole &= QTest::qVerify(!plan[static_cast<std::size_t>(child)].deleted, "!deleted", "", __FILE__, __LINE__);
            whole &= QTest::qVerify(keys.insert(name_key(name)).second, "keys.insert(...).second", qPrintable(name),
                                    __FILE__, __LINE__);
        }
    }
    std::set<int> on_drive;
    for (const int entry : reached) {
        if (plan[static_cast<std::size_t>(entry)].on_drive != no_entry) {
            whole &= QTest::qVerify(on_drive.insert(plan[static_cast<std::size_t>(entry)].on_drive).second, "on_drive.insert", "",
                                    __FILE__, __LINE__);
        }
    }
    for (const PlannedEntry& entry : plan) {
        if (entry.deleted && entry.on_drive != no_entry) {
            whole &= QTest::qVerify(on_drive.insert(entry.on_drive).second, "on_drive.insert", "", __FILE__, __LINE__);
        }
    }
    whole &= QTest::qCompare(on_drive.size(), arrangement.seen().entries.size(), "on_drive.size()",
                             "arrangement.seen().entries.size()", __FILE__, __LINE__);
    return whole;
}

// What a drive holds: each path with its file's size and time, a folder's with none. Equal files are one to it.
using Held = std::optional<std::pair<std::uintmax_t, std::int64_t>>;
using Tree = std::map<std::filesystem::path, Held>;

Tree tree_of(const DriveContents& contents) {
    Tree tree;
    for (std::size_t number = 1; number < contents.entries.size(); ++number) {
        const DriveEntry& entry = contents.entries[number];
        tree.emplace(path_of(contents, static_cast<int>(number)),
                     entry.folder ? Held() : Held(std::pair(entry.size, entry.modified)));
    }
    return tree;
}

DriveContents contents_of(const Tree& tree) {
    DriveContents contents;
    contents.entries.push_back({.folder = true});
    std::map<std::filesystem::path, int> numbers{{std::filesystem::path(), top_entry}};
    // A folder's path comes before those of what is in it.
    for (const auto& [path, held] : tree) {
        const auto number = static_cast<int>(contents.entries.size());
        const int parent = numbers.at(path.parent_path());
        contents.entries.push_back({.name = path.filename().string(),
                                    .folder = !held,
                                    .size = held ? held->first : 0,
                                    .modified = held ? held->second : 0,
                                    .parent = parent});
        contents.entries[static_cast<std::size_t>(parent)].children.push_back(number);
        numbers.emplace(path, number);
    }
    return contents;
}

// The time a file written to a FAT drive has there.
std::int64_t time_on_fat(std::int64_t modified) {
    return std::max(modified, time_without_clock) / fat_time_step * fat_time_step;
}

// A converted copy holds another number of bytes than any file, and has its source's time.
Held converted_copy(std::uintmax_t size, std::int64_t modified) {
    constexpr std::uintmax_t added_by_converting = 1000;
    return std::pair(size + added_by_converting, time_on_fat(modified));
}

// What a new file of the plan is on the drive.
Held copy_held(const Arrangement& list, const DrivePlan& plan, int number) {
    const PlannedEntry& entry = plan.at(static_cast<std::size_t>(number));
    if (entry.replaces != no_entry) {
        const int original = plan.at(static_cast<std::size_t>(entry.replaces)).on_drive;
        const DriveEntry& source = list.seen().entries.at(static_cast<std::size_t>(original));
        return converted_copy(source.size, source.modified);
    }
    return entry.conversion ? converted_copy(size_of_new, list.modified(number))
                            : Held(std::pair(size_of_new, time_on_fat(list.modified(number))));
}

// A write of the list to the tree that can be stopped where the core can: what nothing comes to replace is deleted first,
// then come the moves and new folders, each once its folder is there and its name is free (names that go round in a ring at
// once), then the copies, then the other deletions. What waits for one of these is put where it was when the core
// stops, so it comes in one step with them.
class StepWrite {
public:
    StepWrite(const Arrangement& list, Tree& tree)
        : m_list(list), m_plan(list.write_plan()), m_tree(tree), m_places(m_plan.size()), m_late(m_plan.size()) {
        // NOLINTNEXTLINE(modernize-loop-convert): it grows on the way
        for (std::size_t next = 0; next < m_wanted.size(); ++next) {
            std::ranges::copy(planned(m_wanted[next]).children, std::back_inserter(m_wanted));
        }
        for (std::size_t number = 0; number < list.seen().entries.size(); ++number) {
            m_places[number] = path_of(list.seen(), static_cast<int>(number));
        }
        list_late_deletions();
    }

    // False when the write is whole.
    bool step() {
        if (delete_one(false) || place_one(false) || turn_a_ring(false) || place_one(true)) {
            return true;
        }
        if (std::ranges::all_of(m_wanted, [this](int number) { return is_in_place(number); })) {
            return delete_one(true);
        }
        bool changed = false;
        while (delete_one(true) || place_one(false) || turn_a_ring(true) || place_one(true)) {
            changed = true;
        }
        return changed;
    }

private:
    using Path = std::filesystem::path;

    static std::size_t index(int number) { return static_cast<std::size_t>(number); }
    [[nodiscard]] const PlannedEntry& planned(int number) const { return m_plan.at(index(number)); }

    // In its folder, wherever that is by now; none when the folder is not there yet.
    [[nodiscard]] std::optional<Path> wanted_place(int number) const {
        const std::optional<Path>& folder = m_places[index(planned(number).parent)];
        return folder ? std::optional(*folder / planned(number).name) : std::nullopt;
    }
    [[nodiscard]] bool is_in_place(int number) const {
        return number == top_entry || (m_places[index(number)] && m_places[index(number)] == wanted_place(number));
    }

    void list_late_deletions() {
        const std::vector<DriveEntry>& seen = m_list.seen().entries;
        std::set<std::pair<int, std::string>> new_names;
        for (const int number : m_wanted) {
            if (number != top_entry && planned(number).on_drive == no_entry) {
                new_names.emplace(planned(number).parent, planned(number).name);
            }
        }
        for (std::size_t number = 1; number < seen.size(); ++number) {
            if (m_plan[number].deleted) {
                const int parent = seen[number].parent;
                m_late[number] = planned(parent).deleted ? m_late[index(parent)] : new_names.contains({parent, seen[number].name});
            }
        }
        // The folders of what stays that long do too.
        const auto keep_folders_of = [&](std::size_t number) {
            for (int up = seen[number].parent; planned(up).deleted; up = seen[index(up)].parent) {
                m_late[index(up)] = true;
            }
        };
        for (std::size_t number = 1; number < seen.size(); ++number) {
            if (!m_plan[number].deleted) {
                keep_folders_of(number);
            }
        }
        for (const int number : m_wanted) {
            if (const int original = planned(number).replaces; original != no_entry) {
                m_late[index(original)] = true;
                keep_folders_of(index(original));
            }
        }
    }

    bool delete_one(bool late) {
        for (std::size_t number = m_plan.size(); number-- > 1;) {
            if (m_plan[number].deleted && m_places[number] && (late || !m_late[number]) &&
                std::ranges::none_of(m_tree, [&](const auto& held) { return held.first.parent_path() == *m_places[number]; })) {
                m_tree.erase(*m_places[number]);
                m_places[number].reset();
                return true;
            }
        }
        return false;
    }

    void move(int number, const Path& to) {
        const Path from = *m_places[index(number)];
        for (std::optional<Path>& place : m_places) {
            if (place && std::ranges::mismatch(from, *place).in1 == from.end()) {
                auto held = m_tree.extract(*place);
                *place = *place == from ? to : to / place->lexically_relative(from);
                held.key() = *place;
                m_tree.insert(std::move(held));
            }
        }
    }

    bool place_one(bool files) {
        // NOLINTNEXTLINE(readability-use-anyofallof): it changes what it finds
        for (const int number : m_wanted) {
            const PlannedEntry& entry = planned(number);
            const bool is_copy = !entry.folder && entry.on_drive == no_entry;
            if (is_copy != files || is_in_place(number)) {
                continue;
            }
            const std::optional<Path> to = wanted_place(number);
            const std::optional<Path>& from = m_places[index(number)];
            if (!to || m_tree.contains(*to) || (from && std::ranges::mismatch(*from, *to).in1 == from->end())) {
                continue;
            }
            if (from) {
                move(number, *to);
            } else {
                m_tree.emplace(*to, entry.folder ? Held() : copy_held(m_list, m_plan, number));
                m_places[index(number)] = to;
            }
            return true;
        }
        return false;
    }

    // Two entries that swap their names, or more that pass them on in a ring: one makes room for the others. With `late`
    // also one that takes the name of the deleted folder it is in.
    bool turn_a_ring(bool late) {
        // NOLINTNEXTLINE(readability-use-anyofallof): it changes what it finds
        for (const int number : m_wanted) {
            if (!m_places[index(number)] || is_in_place(number)) {
                continue;
            }
            const Tree tree_before = m_tree;
            const std::vector<std::optional<Path>> places_before = m_places;
            move(number, "made room");
            while (place_one(false) || (late && delete_one(true))) {
            }
            if (is_in_place(number)) {
                return true;
            }
            m_tree = tree_before;
            m_places = places_before;
        }
        return false;
    }

    const Arrangement& m_list;
    DrivePlan m_plan;
    Tree& m_tree;
    // Every folder before what is in it.
    std::vector<int> m_wanted{top_entry};
    // Where each entry is by now; none for one that is not on the drive.
    std::vector<std::optional<Path>> m_places;
    std::vector<bool> m_late;
};

// The tree once the list is written whole.
Tree written(const Arrangement& list, const Tree& before) {
    Tree after;
    const DrivePlan plan = list.write_plan();
    std::vector<int> wanted{top_entry};
    std::vector<std::filesystem::path> places(plan.size());
    for (std::size_t next = 0; next < wanted.size(); ++next) {
        for (const int child : plan.at(static_cast<std::size_t>(wanted[next])).children) {
            const PlannedEntry& entry = plan.at(static_cast<std::size_t>(child));
            const std::filesystem::path& place = places[static_cast<std::size_t>(child)] =
                places[static_cast<std::size_t>(wanted[next])] / entry.name;
            after.emplace(place, entry.on_drive != no_entry ? before.at(path_of(list.seen(), entry.on_drive))
                                 : entry.folder             ? Held()
                                                            : copy_held(list, plan, child));
            wanted.push_back(child);
        }
    }
    return after;
}

// Whether a converted copy of a song without a date is there: that it is the copy cannot be told, so the song stays too.
bool has_undated_copy(const Arrangement& list, const Tree& tree) {
    const std::vector<DriveEntry>& seen = list.seen().entries;
    return std::ranges::any_of(list.replaced_by_conversions(), [&](int song) {
        const DriveEntry& original = seen.at(static_cast<std::size_t>(song));
        return original.modified <= time_without_clock &&
               std::ranges::contains(std::views::values(tree), converted_copy(original.size, original.modified));
    });
}

// Every file of the other tree, as often as there, wherever it is.
bool holds_the_files_of(const Tree& tree, const Tree& other) {
    const auto files_of = [](const Tree& of) {
        std::multiset<Held> files;
        std::ranges::copy_if(std::views::values(of), std::inserter(files, files.end()), [](const Held& held) { return held.has_value(); });
        return files;
    };
    return std::ranges::includes(files_of(tree), files_of(other));
}

// Stops the list's write after each step and goes on with what the list becomes: that ends with what the whole write
// would have left. False after a failed check. Adds the stops to `stops`.
[[nodiscard]] bool comes_through_every_stop(const Arrangement& list, int& stops, const QString& what) {
    Tree half = tree_of(list.seen());
    const Tree whole = written(list, half);
    StepWrite write(list, half);
    int steps = 0;
    for (bool more = true; more; more = write.step()) {
        const Arrangement kept = list.rebased(contents_of(half));
        const QString told = u"%1, stopped after %2 steps: %3 became %4"_s.arg(what).arg(steps).arg(text(list), text(kept));
        const Tree gone_on = written(kept, half);
        const bool comes_out = has_undated_copy(list, half) ? holds_the_files_of(gone_on, whole) : gone_on == whole;
        if (!check_plan(kept) || !QTest::qVerify(comes_out, "comes_out", qPrintable(told), __FILE__, __LINE__)) {
            return false;
        }
        ++steps;
        ++stops;
    }
    return QTest::qVerify(half == whole, "half == whole", qPrintable(what), __FILE__, __LINE__);
}

// Random wishes over a drive whose files are mostly twins of each other: deletions, twins given a deleted one's name and
// place, renames, moves, and new files and folders. FAT holds the time of no new file as it is.
Arrangement twin_wishes(std::mt19937& random) {
    const auto any = [&random](std::size_t count) { return random() % count; };
    const auto one_of = [&any](const auto& entries) { return entries[any(entries.size())]; };
    const QStringList contents{u"1"_s, u"2"_s, u"x/1"_s};
    constexpr std::size_t left_out_of = 6;
    constexpr std::size_t twins_in = 4;
    QStringList lines;
    for (const QString& line : {u"1"_s, u"2"_s, u"3"_s, u"x/"_s, u"x/1"_s, u"x/2"_s, u"x/s/"_s, u"x/s/1"_s, u"y/"_s, u"y/1"_s,
                                u"y/2"_s, u"y/s/"_s, u"y/s/1"_s, u"z/"_s, u"z/1"_s, u"e/"_s}) {
        if (line.endsWith(u'/')) {
            lines.append(line);
        } else if (any(left_out_of) != 0) {
            lines.append(line + u'=' + (any(twins_in) != 0 ? line.last(1) : one_of(contents)));
        }
    }
    Arrangement list(drive(lines));
    const QStringList names{u"1"_s, u"2"_s, u"3"_s, u"x"_s, u"y"_s, u"s"_s, u"new"_s};
    constexpr std::size_t before_fat_in = 4;
    const auto new_file = [&](int change, int parent = -1) {
        IncomingEntry added = file(one_of(names), parent);
        added.modified = (any(before_fat_in) == 0 ? time_before_fat : time_of_new) + change * time_later + 1;
        return added;
    };
    constexpr int changes = 5;
    for (int change = 0; change < changes; ++change) {
        std::vector<int> staying;
        std::ranges::copy_if(list.shown_entries(), std::back_inserter(staying),
                             [&list](int entry) { return !list.is_deleted(entry); });
        std::vector<int> folders;
        std::ranges::copy_if(staying, std::back_inserter(folders), [&list](int entry) { return list.entry(entry).folder; });
        std::erase(staying, top_entry);
        if (staying.empty()) {
            break;
        }
        const int entry = one_of(staying);
        const int target = one_of(folders);
        constexpr std::size_t kinds_of_change = 7;
        constexpr std::size_t deletes = 0;
        constexpr std::size_t replaces = 1;
        constexpr std::size_t replaces_too = 2;
        constexpr std::size_t renames = 3;
        constexpr std::size_t adds = 4;
        constexpr std::size_t adds_folder = 5;
        switch (any(kinds_of_change)) {
        case deletes:
            list.apply(list.delete_entries({entry}));
            break;
        case replaces:
        case replaces_too: {
            const QString name = list.name(entry);
            const int parent = list.entry(entry).parent;
            const int twin = one_of(staying);
            if (list.entry(twin).folder == list.entry(entry).folder && !list.is_within(twin, entry) &&
                !list.is_within(entry, twin)) {
                list.apply(list.delete_entries({entry}));
                list.apply(list.move({twin}, parent, 0).change);
                list.apply(list.rename(twin, name));
            }
            break;
        }
        case renames:
            list.apply(list.rename(entry, one_of(names)));
            break;
        case adds:
            list.apply(list.add(Incoming{{new_file(change)}, {}}, target, 0, DuplicatePolicy::leave_out));
            break;
        case adds_folder:
            list.apply(list.add(Incoming{{folder(one_of(names)), new_file(change, 0)}, {}}, target, 0,
                                DuplicatePolicy::leave_out));
            break;
        default:
            list.apply(list.move({entry}, target, 0).change);
        }
    }
    return list;
}

// Songs of one time, as when an MP3 was made from a FLAC and kept its date.
DriveContents songs(const QStringList& paths) {
    DriveContents contents = drive(paths);
    for (DriveEntry& entry : contents.entries | std::views::drop(1)) {
        entry.modified = time_of_top;
    }
    return contents;
}

// The reading with the entry of that path lying in a work folder, under the name it waits for.
DriveContents waiting_for(DriveContents contents, std::string_view path, const std::string& name) {
    for (std::size_t number = 1; number < contents.entries.size(); ++number) {
        if (path_of(contents, static_cast<int>(number)) == path) {
            contents.entries[number].left_at = "TIDYSTK1/" + name;
        }
    }
    return contents;
}

// What is to be deleted, by its paths on the drive.
QStringList deleted_paths(const Arrangement& list) {
    QStringList paths;
    std::ranges::transform(list.deletions(), std::back_inserter(paths), [&list](int entry) { return list.path_on_drive(entry); });
    return paths;
}

// The entry at the path the list gives it, not one marked deleted.
int at(const Arrangement& list, const QString& path) {
    int found = top_entry;
    for (const QString& name : path.split(u'/')) {
        const std::vector<int>& inside = list.children(found);
        const auto next = std::ranges::find_if(inside, [&](int entry) { return list.name(entry) == name && !list.is_deleted(entry); });
        if (next == inside.end()) {
            return no_entry;
        }
        found = *next;
    }
    return found;
}

void add_new(Arrangement& list, const QString& name, int folder) {
    list.apply(list.add(Incoming{{file(name)}, {}}, folder, 0, DuplicatePolicy::leave_out));
}

// With a song of the drive and a new one in it, where they are given. Nothing where it merges into one that is there.
void add_new_folder(Arrangement& list, const QString& name, int parent, int song, const QString& new_song) {
    const auto added = static_cast<int>(list.plan().size());
    list.apply(list.add(Incoming{{folder(name)}, {}}, parent, 0, DuplicatePolicy::leave_out));
    if (std::cmp_equal(list.plan().size(), added)) {
        return;
    }
    if (!new_song.isEmpty()) {
        add_new(list, new_song, added);
    }
    if (song != no_entry) {
        list.apply(list.move({song}, added, 0).change);
    }
}

// The two of one folder, by the names they have now.
void swap_names(Arrangement& list, const QString& name, const QString& other) {
    const int first = at(list, name);
    const int second = at(list, other);
    list.apply(list.rename(first, u"on its way"_s));
    list.apply(list.rename(second, name));
    list.apply(list.rename(first, other));
}

AudioFormat other_format(const Arrangement& list, int song) {
    return list.name(song).endsWith(u".flac"_s) ? AudioFormat::mp3 : AudioFormat::flac;
}

// The file beside the song that has the name its converted copy is to get; else no_entry.
int in_the_way_of(const Arrangement& list, int song, const std::vector<int>& files) {
    const QString ending = other_format(list, song) == AudioFormat::mp3 ? u".mp3"_s : u".flac"_s;
    const QString wanted = list.name(song).section(u'.', 0, 0) + ending;
    const auto found = std::ranges::find_if(files, [&](int other) {
        return list.entry(other).parent == list.entry(song).parent && list.name(other) == wanted;
    });
    return found == files.end() ? no_entry : *found;
}

enum class Wish : std::uint8_t {
    convert,
    convert_over_another,
    rename_folder,
    swap_folders,
    move_folder,
    move_song,
    delete_one,
    add,
    add_folder,
};

// Random wishes over a drive of songs that are there as FLAC and as MP3, most of one time: conversions, also to the name
// of a song deleted or renamed before, deletions, moves, new files, and folders renamed, moved and swapped.
Arrangement song_wishes(std::mt19937& random) {
    const auto any = [&random](std::size_t count) { return random() % count; };
    const auto one_of = [&any](const auto& entries) { return entries[any(entries.size())]; };
    constexpr std::size_t left_out_of = 5;
    constexpr std::size_t another_time_in = 5;
    constexpr std::size_t no_clock_in = 10;
    QStringList lines;
    for (const QString& line : {u"1.flac"_s, u"1.mp3"_s, u"x/"_s, u"x/1.flac"_s, u"x/1.mp3"_s, u"x/s/"_s, u"x/s/1.flac"_s,
                                u"x/s/1.mp3"_s, u"y/"_s, u"y/1.flac"_s, u"y/1.mp3"_s, u"y/s/"_s, u"y/s/1.mp3"_s}) {
        if (line.endsWith(u'/') || any(left_out_of) != 0) {
            lines.append(line);
        }
    }
    DriveContents contents = songs(lines);
    for (std::size_t number = 1; number < contents.entries.size(); ++number) {
        if (any(another_time_in) == 0) {
            contents.entries[number].modified += static_cast<std::int64_t>(number) * time_later;
        } else if (any(no_clock_in) == 0) {
            contents.entries[number].modified = time_without_clock;
        }
    }
    Arrangement list(contents);
    const QStringList folder_names{u"x"_s, u"y"_s, u"z"_s, u"Album"_s};
    constexpr std::array wishes{Wish::convert,       Wish::convert_over_another, Wish::convert_over_another,
                                Wish::rename_folder, Wish::swap_folders,         Wish::move_folder,
                                Wish::move_song,     Wish::delete_one,           Wish::add,
                                Wish::add_folder};
    constexpr std::size_t folder_deleted_in = 4;
    constexpr int changes = 5;
    for (int change = 0; change < changes; ++change) {
        std::vector<int> files;
        std::vector<int> folders;
        for (const int entry : list.shown_entries()) {
            if (entry != top_entry && !list.is_deleted(entry)) {
                (list.entry(entry).folder ? folders : files).push_back(entry);
            }
        }
        if (files.empty() || folders.empty()) {
            break;
        }
        const int song = one_of(files);
        const int folder = one_of(folders);
        switch (one_of(wishes)) {
        case Wish::convert:
            list.apply(list.convert({song}, other_format(list, song)).change);
            break;
        case Wish::convert_over_another:
            if (const int other = in_the_way_of(list, song, files); other != no_entry) {
                list.apply(any(2) == 0 ? list.delete_entries({other}) : list.rename(other, u"old "_s + list.name(other)));
            }
            list.apply(list.convert({song}, other_format(list, song)).change);
            break;
        case Wish::rename_folder:
            list.apply(list.rename(folder, one_of(folder_names)));
            break;
        case Wish::swap_folders:
            if (const int other = one_of(folders);
                other != folder && list.entry(other).parent == top_entry && list.entry(folder).parent == top_entry) {
                swap_names(list, list.name(folder), list.name(other));
            }
            break;
        case Wish::move_folder:
            list.apply(list.move({folder}, any(2) == 0 ? top_entry : one_of(folders), 0).change);
            break;
        case Wish::move_song:
            list.apply(list.move({song}, folder, 0).change);
            break;
        case Wish::delete_one:
            list.apply(list.delete_entries({any(folder_deleted_in) == 0 ? folder : song}));
            break;
        case Wish::add:
            add_new(list, u"new %1.mp3"_s.arg(change), folder);
            break;
        case Wish::add_folder: {
            const int parent = any(2) == 0 ? top_entry : folder;
            const int moved = any(2) == 0 ? song : no_entry;
            const QString new_song = any(2) == 0 ? u"new %1.mp3"_s.arg(change) : QString();
            add_new_folder(list, one_of(folder_names), parent, moved, new_song);
            break;
        }
        }
    }
    return list;
}

// Another program adds entries of the names to the drive, and removes others.
void change_by_another_program(Tree& tree, const QStringList& names, std::mt19937& random) {
    const auto any = [&random](std::size_t count) { return random() % count; };
    constexpr int most_changes = 3;
    for (int change = 0; change < most_changes; ++change) {
        std::vector<std::filesystem::path> paths{{}};
        std::ranges::copy(std::views::keys(tree), std::back_inserter(paths));
        const std::filesystem::path chosen = paths[any(paths.size())];
        if (chosen.empty() || (tree.at(chosen) == std::nullopt && any(2) == 0)) {
            const std::uintmax_t size = size_on_drive + static_cast<std::uintmax_t>(change);
            tree.emplace(chosen / names[static_cast<qsizetype>(any(static_cast<std::size_t>(names.size())))].toStdString(),
                         any(3) == 0 ? Held() : Held(std::pair(size, time_of_new)));
        } else {
            std::erase_if(tree, [&chosen](const auto& held) {
                return std::ranges::mismatch(chosen, held.first).in1 == chosen.end();
            });
        }
    }
}

// What the carried-over list deletes is as a file the user marked, or as a song he converted of which there may be a copy:
// another file of its time that stays.
[[nodiscard]] bool deletes_only_what_was_marked(const Arrangement& list, const Arrangement& kept) {
    const std::vector<DriveEntry>& before = list.seen().entries;
    const std::vector<DriveEntry>& now = kept.seen().entries;
    const auto may_go = [&](const DriveEntry& file) {
        const bool has_copy = std::ranges::any_of(std::views::iota(std::size_t{1}, now.size()), [&](std::size_t other) {
            return !now[other].folder && now[other].modified == file.modified && !kept.is_deleted(static_cast<int>(other));
        });
        return std::ranges::any_of(std::views::iota(std::size_t{1}, before.size()), [&](std::size_t number) {
            const int entry = static_cast<int>(number);
            return !before[number].folder && before[number].size == file.size && before[number].modified == file.modified &&
                   (list.is_deleted(entry) || (list.conversion(entry) && has_copy));
        });
    };
    return std::ranges::all_of(std::views::iota(std::size_t{1}, now.size()), [&](std::size_t number) {
        return now[number].folder || !kept.is_deleted(static_cast<int>(number)) || may_go(now[number]);
    });
}

// Every new file of the list is still to come, but those told as dropped with their folder. None is on the drive yet.
[[nodiscard]] bool still_brings_new_files(const Arrangement& list, const Arrangement& kept, const QStringList& dropped) {
    const auto is_new_file = [](const Arrangement& of, int entry) {
        return !of.entry(entry).folder && of.entry(entry).on_drive == no_entry && !of.is_deleted(entry);
    };
    const auto is_dropped = [&](int entry) {
        for (int up = entry; list.entry(up).on_drive == no_entry; up = list.entry(up).parent) {
            if (dropped.contains(list.name(up))) {
                return true;
            }
        }
        return false;
    };
    const std::vector<int> coming = kept.shown_entries();
    return std::ranges::all_of(list.shown_entries(), [&](int entry) {
        return !is_new_file(list, entry) || is_dropped(entry) || std::ranges::any_of(coming, [&](int other) {
            return is_new_file(kept, other) && kept.entry(other).source == list.entry(entry).source &&
                   kept.modified(other) == list.modified(entry);
        });
    });
}

class ArrangementTest : public QObject {
    Q_OBJECT

private slots:
    void init() { entries_on_drives().clear(); }

    void names_fit_the_drive_data() {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("fitting");
        QTest::newRow("plain") << u"Prší.mp3"_s << u"Prší.mp3"_s;
        QTest::newRow("forbidden") << u"a:b?*.mp3"_s << u"a_b__.mp3"_s;
        QTest::newRow("control") << u"a\nb"_s << u"a_b"_s;
        QTest::newRow("ends") << u"a. ."_s << u"a"_s;
        QTest::newRow("dots") << u".."_s << u"_"_s;
        QTest::newRow("empty") << QString() << u"_"_s;
        QTest::newRow("hidden") << u".hidden"_s << u".hidden"_s;
        QTest::newRow("work folder") << u"tidystk1"_s << u"tidystk1_"_s;
        QTest::newRow("plug") << u"TIDYST42"_s << u"TIDYST42_"_s;
        QTest::newRow("sharp s") << u"Straße.mp3"_s << u"Straße.mp3"_s;
        QTest::newRow("boot") << u"BootMgr"_s << u"BootMgr_"_s;
        QTest::newRow("copy") << u"tidystk.tmp"_s << u"tidystk.tmp_"_s;
        constexpr qsizetype too_long = 300;
        constexpr qsizetype longest_stem = 251;
        QTest::newRow("long") << QString(too_long, u'x') + u".mp3"_s << QString(longest_stem, u'x') + u".mp3"_s;
    }

    void names_fit_the_drive() {
        QFETCH(const QString, name);
        QFETCH(const QString, fitting);
        QCOMPARE(name_for_drive(name, {}), fitting);
        QCOMPARE(fault_in(fitting, {}), NameFault::none);
        QCOMPARE(fault_in(name, {}) == NameFault::none, name == fitting);
    }

    // Its files would be taken for deleted ones.
    void a_new_folder_at_the_top_is_never_called_like_a_trash() {
        for (const QString& name : {u".Trash"_s, u".Trash-1000"_s}) {
            QCOMPARE(fault_in(name, {.folder = true}), NameFault::reserved);
            QCOMPARE(name_for_drive(name, {.folder = true}), name + u'_');
            QCOMPARE(fault_in(name, {}), NameFault::none);
            QCOMPARE(fault_in(name, {.path = {u"d"_s}, .folder = true}), NameFault::none);
        }
        // The longest name there is, with no room for a sign more.
        constexpr qsizetype longest_name = 255;
        const QString trash = u".Trash-"_s;
        const QString longest = trash + QString(longest_name - trash.size(), u'1');
        Arrangement list(drive({u"a"_s}));
        list.apply(list.add(Incoming{{folder(longest)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const int added = list.children(top_entry).front();
        QVERIFY(!list.is_trash(added));
        QCOMPARE(list.name(added).size(), longest_name);
    }

    void boot_names_are_plain_for_folders_and_elsewhere() {
        QCOMPARE(name_for_drive(u"boot"_s, {}), u"boot"_s);
        QCOMPARE(name_for_drive(u"bootmgr"_s, {.folder = true}), u"bootmgr"_s);
        QCOMPARE(name_for_drive(u"EFI"_s, {.folder = true}), u"EFI"_s);
        QCOMPARE(name_for_drive(u"bootmgr"_s, {.path = {u"d"_s}}), u"bootmgr"_s);
        QCOMPARE(name_for_drive(u"a.efi"_s, {.path = {u"d"_s}}), u"a.efi"_s);
    }

    void a_boot_file_s_name_stays_within_the_limit() {
        constexpr qsizetype longest_name = 255;
        const QString name = QString(longest_name, u'x') + u".efi"_s;
        const QString fitting = name_for_drive(name, {.path = {u"EFI"_s}});
        QCOMPARE(fitting.size(), longest_name);
        QCOMPARE(fault_in(fitting, {.path = {u"EFI"_s}}), NameFault::none);
    }

    void tells_boot_files_by_their_place_data() {
        QTest::addColumn<bool>("boot");
        for (const auto* path : {"EFI/BOOT/BOOTX64.EFI", "efi/boot/bootaa64.efi", "EFI/ubuntu/grubx64.efi",
                                 "EFI/shell.efi", "EFI/Linux/fedora.efi", "loader/entries/arch.conf", "ldlinux.sys",
                                 "SYSLINUX.CFG", "syslinux/syslinux.cfg", "syslinux/ldlinux.sys",
                                 "boot/syslinux/syslinux.cfg", "boot/syslinux/ldlinux.sys", "isolinux/isolinux.bin", "boot/isolinux/isolinux.bin",
                                 "EFI/Microsoft/Boot/bootmgfw.efi", "tools/ldlinux.sys", "boot/my/ldlinux.sys",
                                 "boot/grub/menu.lst", "boot/grub/grub.conf", "start4.elf", "kernel_2712.img", "kernel8.img",
                                 "boot/grub/grub.cfg", "boot/grub2/grub.cfg", "grub/grub.cfg", "grub2/grub.cfg",
                                 "grldr", "extlinux/extlinux.conf", "boot/extlinux/extlinux.conf", "bootcode.bin",
                                 "bootmgr", "NTLDR", "IO.SYS", "KERNEL.SYS"}) {
            QTest::newRow(path) << true;
        }
        for (const auto* path : {"boot", "EFI", "efi.mp3", "boot/01 Intro.mp3", "EFI/01 Intro.mp3", "EFI/BOOT/cover.jpg",
                                 "casper", "casper/song.flac", "bootmgr.mp3", "Music/bootmgr", "Music/EFI/BOOT/BOOTX64.EFI",
                                 "EFI/a/b/c/d.efi", "menu.lst", "img/kernel8.img", ".Trash-1000/files/ldlinux.sys", "BOOTX64.EFI", "boot/BOOTX64.EFI", "boot/grub.cfg", "grub.cfg",
                                 "loader/song.conf", "EFI/BOOT/BOOTX64.EFI_", "syslinux.cfg.txt", "kernel.sys/a"}) {
            QTest::newRow(path) << false;
        }
    }

    void tells_boot_files_by_their_place() {
        QFETCH(const bool, boot);
        const QString path = QString::fromLatin1(QTest::currentDataTag());
        QCOMPARE(is_boot_file(path.split(u'/')), boot);
        // The same among the files of a folder, where a folder of that name is none.
        const QTemporaryDir root;
        const std::filesystem::path place = std::filesystem::path(root.path().toStdString()) / path.toStdString();
        std::filesystem::create_directories(place);
        QVERIFY(!find_boot_file(root.path().toStdString()));
        std::filesystem::remove(place);
        std::ofstream(place).put('x');
        const auto found = find_boot_file(root.path().toStdString());
        QCOMPARE(found.has_value(), boot);
        QVERIFY(!found || *found == path.toStdString());
    }

    void finds_boot_files_an_interrupted_run_left() {
        const QTemporaryDir root;
        const std::filesystem::path top = root.path().toStdString();
        std::filesystem::create_directories(top / "TIDYSTK1/EFI/TIDYSTK2");
        QVERIFY(!find_boot_file(top));
        std::ofstream(top / "TIDYSTK1/EFI/TIDYSTK2/shell.efi").put('x');
        QCOMPARE(find_boot_file(top), std::optional<std::filesystem::path>("EFI/shell.efi"));
    }

    void a_dropped_boot_file_gets_another_name() {
        Arrangement list(drive({u"boot/"_s, u"boot/grub/"_s}));
        list.apply(list.add(Incoming{{folder(u"EFI"_s), folder(u"BOOT"_s, 0), file(u"BOOTX64.EFI"_s, 1),
                                      file(u"cover.jpg"_s, 1)},
                                     {}},
                            top_entry, -1, DuplicatePolicy::leave_out));
        list.apply(list.add(Incoming{{file(u"grub.cfg"_s)}, {}}, find(list, u"grub"_s), -1, DuplicatePolicy::leave_out));
        QCOMPARE(text(list), u"boot(grub(grub.cfg_)) EFI(BOOT(BOOTX64.EFI_ cover.jpg))"_s);
        QCOMPARE(list.name_before(find(list, u"grub.cfg_"_s)), u"grub.cfg"_s);
        // The second one is told by the name it has got.
        const Incoming again{{folder(u"efi"_s), folder(u"boot"_s, 0), file(u"bootx64.efi"_s, 1)}, {}};
        QCOMPARE(list.count_duplicates(again, top_entry), 1);
    }

    void no_character_is_cut_in_half() {
        constexpr qsizetype stem = 250;
        const QString name = QString(stem, u'x') + u"\U0001F600y.mp3"_s;
        const QString fitting = name_for_drive(name, {.path = {u"d"_s}});
        QCOMPARE(fitting, QString(stem, u'x') + u".mp3"_s);
    }

    void names_are_compared_as_a_drive_does() {
        QCOMPARE(name_key(u"Žena.MP3"_s), name_key(u"žena.mp3"_s));
        QVERIFY(name_key(u"Straße"_s) != name_key(u"Strasse"_s));
    }

    void free_names_count_on() {
        const QStringList taken{u"a.mp3"_s, u"a (2).mp3"_s, u"dir.x"_s};
        const auto is_taken = [&taken](const QString& name) { return taken.contains(name); };
        QCOMPARE(free_name(u"a.mp3"_s, false, is_taken), u"a (3).mp3"_s);
        QCOMPARE(free_name(u"dir.x"_s, true, is_taken), u"dir.x (2)"_s);
        QCOMPARE(free_name(u"b"_s, false, is_taken), u"b"_s);
    }

    void moves_mark_what_moved() {
        Arrangement list(drive({u"a"_s, u"b"_s, u"c"_s, u"d/"_s, u"d/x"_s}));
        QVERIFY(!list.differs_from_drive());
        list.apply(list.move({find(list, u"c"_s)}, top_entry, 0).change);
        QCOMPARE(text(list), u"c a b d(x)"_s);
        QCOMPARE(marks(list), QStringList{u"c:Moved"_s});
        QVERIFY(list.differs_from_drive());
        list.apply(list.move({find(list, u"c"_s)}, top_entry, 3).change);
        QCOMPARE(text(list), u"a b c d(x)"_s);
        QVERIFY(!list.differs_from_drive());
        list.apply(list.move({find(list, u"b"_s)}, find(list, u"d"_s), -1).change);
        QCOMPARE(text(list), u"a c d(x b)"_s);
        QCOMPARE(marks(list), (QStringList{u"d:Changed inside"_s, u"b:Moved"_s}));
    }

    void moves_to_itself_change_nothing() {
        const Arrangement list(drive({u"a"_s, u"b"_s, u"d/"_s, u"d/e/"_s}));
        QVERIFY(list.move({find(list, u"b"_s)}, top_entry, 1).change.empty());
        QVERIFY(list.move({find(list, u"b"_s)}, top_entry, 2).change.empty());
        QVERIFY(list.move({find(list, u"d"_s)}, find(list, u"e"_s), 0).change.empty());
        QVERIFY(list.move({find(list, u"d"_s)}, find(list, u"d"_s), 0).change.empty());
    }

    void moves_refuse_a_taken_name() {
        const Arrangement list(drive({u"a"_s, u"d/"_s, u"d/A"_s, u"d/boot/"_s, u"d/boot/grub/"_s, u"d/boot/grub/grub.cfg"_s,
                                      u"d/bootmgr"_s, u"d/EFI/"_s, u"d/EFI/song"_s, u"d/EFI/x/"_s, u"d/EFI/x/song.efi"_s}));
        const auto move = list.move({find(list, u"a"_s)}, find(list, u"d"_s), 0);
        QVERIFY(move.change.empty());
        QCOMPARE(move.name_taken, QStringList{u"a"_s});
        // At the top these would make the drive one that starts a computer, by their names or by what is in them.
        for (const auto& name : {u"boot"_s, u"bootmgr"_s, u"EFI"_s}) {
            QCOMPARE(list.move({find(list, name)}, top_entry, 0).boot_files, QStringList{name});
        }
        QVERIFY(list.move({find(list, u"grub"_s)}, top_entry, 0).change.empty());
        QVERIFY(list.move({find(list, u"song.efi"_s)}, find(list, u"EFI"_s), 0).boot_files.empty());
        const Arrangement plain(drive({u"d/"_s, u"d/boot/"_s, u"d/boot/song"_s}));
        QVERIFY(plain.move({find(plain, u"boot"_s)}, top_entry, 0).boot_files.empty());
        // That is what is said of a name that is taken as well.
        const Arrangement both(drive({u"efi/"_s, u"d/"_s, u"d/EFI/"_s, u"d/EFI/song.efi"_s}));
        const auto refused = both.move({find(both, u"EFI"_s)}, top_entry, 0);
        QCOMPARE(refused.boot_files, QStringList{u"EFI"_s});
        QVERIFY(refused.name_taken.empty());
    }

    void a_moved_folder_takes_its_chosen_files_along() {
        Arrangement list(drive({u"d/"_s, u"d/x"_s, u"e/"_s}));
        list.apply(list.move({find(list, u"d"_s), find(list, u"x"_s)}, find(list, u"e"_s), 0).change);
        QCOMPARE(text(list), u"e(d(x))"_s);
    }

    // The trash is never a target: what lands in it is invisible and not deleted.
    void a_trash_folder_is_no_target() {
        Arrangement list(drive({u"a"_s, u".Trash-1000/"_s, u".Trash-1000/z"_s}));
        const int trash = find(list, u".Trash-1000"_s);
        QVERIFY(list.move({find(list, u"a"_s)}, trash, 0).change.empty());
        QVERIFY(list.add(Incoming{{file(u"n"_s)}, {}}, trash, -1, DuplicatePolicy::leave_out).empty());
    }

    // The list and its model have one answer, also in the flags by which the view lets the pointer drop on a row.
    void entries_come_only_into_a_folder_that_takes_them() {
        DriveContents contents = drive({u"a"_s, u"d/"_s, u".Trash-1000/"_s, u"gone/"_s, u"m/"_s, u"b"_s});
        constexpr std::size_t mounted = 5;
        contents.entries[mounted].other_drive = true;
        DriveModel model;
        model.set_arrangement(Arrangement(contents));
        model.delete_entries({find(model.arrangement(), u"gone"_s)});
        const int moved = find(model.arrangement(), u"a"_s);
        const std::unique_ptr<QMimeData> dragged(model.mimeData({model.index_of(moved)}));
        for (const QString& name : {u"d"_s, u".Trash-1000"_s, u"gone"_s, u"m"_s, u"b"_s}) {
            const int entry = find(model.arrangement(), name);
            const QModelIndex index = model.index_of(entry);
            const bool takes = name == u"d"_s;
            Arrangement list = model.arrangement();
            QCOMPARE(model.flags(index).testFlag(Qt::ItemIsDropEnabled), takes);
            if (list.entry(entry).folder) {
                QCOMPARE(model.canDropMimeData(dragged.get(), Qt::MoveAction, -1, -1, index), takes);
                QCOMPARE(!list.move({moved}, entry, 0).change.empty(), takes);
                QCOMPARE(!list.add(Incoming{{file(u"new"_s)}, {}}, entry, 0, DuplicatePolicy::leave_out).empty(), takes);
            }
        }
    }

    void sorts_by_name_and_date() {
        Arrangement list(drive({u"10"_s, u"d/"_s, u"d/b"_s, u"d/a"_s, u".Trash-1000/"_s, u".Trash-1000/z"_s,
                                u".Trash-1000/y"_s, u"2"_s}));
        const Arrangement before = list;
        list.apply(list.sort(top_entry, SortKey::name));
        QCOMPARE(text(list), u"2 10 d(a b) .Trash-1000(z y)"_s);
        list = before;
        list.apply(list.sort(find(list, u"d"_s), SortKey::name));
        QCOMPARE(text(list), u"10 d(a b) .Trash-1000(z y) 2"_s);
        list.apply(list.sort(top_entry, SortKey::date));
        QCOMPARE(text(list), u"2 d(a b) 10 .Trash-1000(z y)"_s);
    }

    void sorts_by_track_where_there_is_one() {
        Arrangement list(drive({u"z.mp3"_s, u"cover.jpg"_s, u"y.mp3"_s, u"x.mp3"_s, u"w.mp3"_s, u"d/"_s, u"d/b.mp3"_s,
                                u"d/a.mp3"_s}));
        list.set_tags(find(list, u"z.mp3"_s), track(1, 2));
        constexpr int two_digits = 10;
        list.set_tags(find(list, u"y.mp3"_s), track(two_digits, 1));
        list.set_tags(find(list, u"x.mp3"_s), track(2, 1));
        list.set_tags(find(list, u"w.mp3"_s), AudioTags{});
        list.apply(list.sort(top_entry, SortKey::track));
        QCOMPARE(text(list), u"x.mp3 y.mp3 z.mp3 w.mp3 cover.jpg d(b.mp3 a.mp3)"_s);
    }

    void adds_and_takes_out() {
        Arrangement list(drive({u"a"_s, u"d/"_s, u"d/x"_s}));
        const Incoming incoming{{file(u"a"_s), folder(u"D"_s), file(u"x"_s, 1), file(u"y"_s, 1), folder(u"n?"_s),
                                 file(u"z"_s, 4), file(u"q:r"_s)},
                                {}};
        QCOMPARE(list.count_duplicates(incoming, top_entry), 2);
        Arrangement both = list;
        list.apply(list.add(incoming, top_entry, 1, DuplicatePolicy::leave_out));
        QCOMPARE(text(list), u"a n_(z) q_r d(x y)"_s);
        QCOMPARE(list.name_before(find(list, u"q_r"_s)), u"q:r"_s);
        QCOMPARE(marks(list), (QStringList{u"n_:New"_s, u"q_r:New"_s, u"d:Changed inside"_s, u"z:New"_s, u"y:New"_s}));
        QCOMPARE(files_to_copy(list), 3);
        QCOMPARE(bytes_of(list).new_files, 3 * size_of_new);
        both.apply(both.add(incoming, top_entry, -1, DuplicatePolicy::keep_both));
        QCOMPARE(text(both), u"a d(x x (2) y) a (2) n_(z) q_r"_s);

        QVERIFY(!list.are_new({find(list, u"a"_s)}));
        QVERIFY(!list.are_new({find(list, u"n_"_s), find(list, u"a"_s)}));
        QVERIFY(list.are_new({find(list, u"n_"_s), find(list, u"y"_s)}));
        list.apply(list.delete_entries({find(list, u"n_"_s), find(list, u"y"_s)}));
        QCOMPARE(text(list), u"a q_r d(x)"_s);
        list.apply(list.add(Incoming{{folder(u"n"_s)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        list.apply(list.move({find(list, u"a"_s)}, find(list, u"n"_s), 0).change);
        // A file from the drive is in it.
        QVERIFY(!list.are_new({find(list, u"n"_s)}));
    }

    void two_dropped_files_of_one_name_both_come() {
        Arrangement list(drive({}));
        list.apply(list.add(Incoming{{file(u"a"_s), file(u"A"_s)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        QCOMPARE(text(list), u"a A (2)"_s);
    }

    // The question's number is what "Leave those out" leaves out.
    void asks_about_as_many_as_are_left_out() {
        DriveContents contents = drive({u"a"_s, u"d/"_s, u"d/x"_s, u"f/"_s, u"e"_s, u"gone"_s, u"m/"_s});
        contents.entries.back().other_drive = true;
        Arrangement list(contents);
        list.apply(list.delete_entries({find(list, u"gone"_s)}));
        const Incoming incoming{{file(u"a"_s), file(u"A"_s), folder(u"d"_s), file(u"x"_s, 2), folder(u"D"_s), file(u"X"_s, 4),
                                 file(u"f"_s), folder(u"e"_s), file(u"x"_s, 7), file(u"gone"_s), folder(u"m"_s), file(u"x"_s, 10),
                                 folder(u"n"_s), file(u"y"_s, 12), folder(u"N"_s), file(u"y"_s, 14)},
                                {}};
        constexpr int left_out = 4;
        QCOMPARE(list.count_duplicates(incoming, top_entry), left_out);
        const std::size_t before = list.plan().size();
        Arrangement both = list;
        list.apply(list.add(incoming, top_entry, -1, DuplicatePolicy::leave_out));
        both.apply(both.add(incoming, top_entry, -1, DuplicatePolicy::keep_both));
        QCOMPARE(both.plan().size() - list.plan().size(), std::size_t{left_out});
        // The folders d, D and N merged.
        constexpr std::size_t merged = 3;
        QCOMPARE(both.plan().size() - before, incoming.entries.size() - merged);
        QVERIFY(check_plan(list));
        QVERIFY(check_plan(both));
        QCOMPARE(text(list), u"a d(x) f() e gone m() f (2) e (2)(x) gone m (2)(x) n(y y (2))"_s);
    }

    void a_folder_over_a_file_of_its_name_is_no_duplicate() {
        // A folder dropped where a file of its name is listed comes under a free name, also under "Leave those out",
        // and counts as no duplicate.
        Arrangement list(drive({u"Music"_s, u"a"_s}));
        const Incoming incoming{{folder(u"Music"_s), file(u"song.mp3"_s, 0)}, {}};
        QCOMPARE(list.count_duplicates(incoming, top_entry), 0);
        list.apply(list.add(incoming, top_entry, -1, DuplicatePolicy::leave_out));
        QCOMPARE(text(list), u"Music a Music (2)(song.mp3)"_s);
        QVERIFY(check_plan(list));
        // A file over a folder of its name, the same.
        Arrangement other(drive({u"Music/"_s, u"Music/song.mp3"_s, u"a"_s}));
        QCOMPARE(other.count_duplicates(Incoming{{file(u"Music"_s)}, {}}, top_entry), 0);
        other.apply(other.add(Incoming{{file(u"Music"_s)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        QCOMPARE(text(other), u"Music(song.mp3) a Music (2)"_s);
        QVERIFY(check_plan(other));
        // Under "Add them as well" too.
        Arrangement both(drive({u"Music"_s}));
        both.apply(both.add(Incoming{{folder(u"Music"_s)}, {}}, top_entry, -1, DuplicatePolicy::keep_both));
        QCOMPARE(text(both), u"Music Music (2)()"_s);
        QVERIFY(check_plan(both));
    }

    void changes_are_taken_back() {
        Arrangement list(drive({u"a"_s, u"b"_s, u"d/"_s}));
        const auto move = list.move({find(list, u"a"_s)}, find(list, u"d"_s), 0);
        list.apply(move.change);
        QCOMPARE(text(list), u"b d(a)"_s);
        list.take_back(move.change);
        QCOMPARE(text(list), u"a b d()"_s);
        QVERIFY(!list.differs_from_drive());
    }

    void keeps_wishes_over_a_changed_drive() {
        Arrangement list(drive({u"a"_s, u"b"_s, u"c"_s, u"d/"_s, u"d/x"_s}));
        list.apply(list.move({find(list, u"c"_s)}, top_entry, 0).change);
        list.apply(list.move({find(list, u"x"_s)}, top_entry, 0).change);
        list.apply(list.add(Incoming{{file(u"new"_s), folder(u"f"_s), file(u"in"_s, 1)}, {}}, top_entry, 1,
                            DuplicatePolicy::leave_out));
        QCOMPARE(text(list), u"x new f(in) c a b d()"_s);
        // b is gone, e came, and a part of the copying was done.
        DriveContents fresh = drive({u"a"_s, u"c"_s, u"d/"_s, u"d/x"_s, u"e"_s, u"f/"_s, u"new"_s});
        fresh.entries.back().size = size_of_new;
        fresh.entries.back().modified = time_of_new;
        const Arrangement kept = list.rebased(fresh);
        QCOMPARE(text(kept), u"x new f(in) c a d() e"_s);
        QCOMPARE(kept.entry(find(kept, u"in"_s)).on_drive, no_entry);
        QVERIFY(kept.entry(find(kept, u"new"_s)).on_drive != no_entry);
        QVERIFY(kept.entry(find(kept, u"f"_s)).on_drive != no_entry);
        QCOMPARE(text(list.rebased(drive({}))), u"new f(in)"_s);
    }

    void a_new_file_is_not_taken_for_the_one_it_replaces() {
        Arrangement list(drive({u"song"_s, u"old/"_s}));
        list.apply(list.move({find(list, u"song"_s)}, find(list, u"old"_s), 0).change);
        IncomingEntry replacement = file(u"song"_s);
        replacement.size = size_of(u"song"_s);
        list.apply(list.add(Incoming{{replacement}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QCOMPARE(text(list), u"song old(song)"_s);
        // Another program added a file.
        const Arrangement kept = list.rebased(drive({u"song"_s, u"old/"_s, u"other"_s}));
        QCOMPARE(text(kept), u"song old(song) other"_s);
        QCOMPARE(files_to_copy(kept), 1);
        QVERIFY(kept.entry(find(kept, u"song"_s)).on_drive == no_entry);
    }

    // Stopped when the folders were in place and the files not all copied.
    void a_moved_folder_is_not_taken_for_the_one_that_replaces_it() {
        Arrangement list(drive({u"d/"_s, u"d/x"_s, u"e/"_s}));
        list.apply(list.move({find(list, u"d"_s)}, find(list, u"e"_s), 0).change);
        list.apply(list.add(Incoming{{folder(u"d"_s), file(u"x"_s, 0)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QCOMPARE(text(list), u"d(x) e(d(x))"_s);
        const Arrangement done = list.rebased(drive({u"d/"_s, u"e/"_s, u"e/d/"_s, u"e/d/x=d/x"_s}));
        QCOMPARE(text(done), u"d(x) e(d(x))"_s);
        QCOMPARE(files_to_copy(done), 1);
        // The folders differ from each other in nothing.
        Arrangement empty(drive({u"d/"_s, u"e/"_s}));
        empty.apply(empty.move({find(empty, u"d"_s)}, find(empty, u"e"_s), 0).change);
        empty.apply(empty.add(Incoming{{folder(u"d"_s)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QVERIFY(!empty.rebased(drive({u"d/"_s, u"e/"_s, u"e/d/"_s})).differs_from_drive());
        // Nothing is done yet.
        QCOMPARE(text(list.rebased(drive({u"d/"_s, u"d/x"_s, u"e/"_s}))), u"d(x) e(d(x))"_s);
        // Two that changed places already.
        Arrangement swapped(drive({u"p/"_s, u"p/d/"_s, u"p/d/1"_s, u"q/"_s, u"q/d/"_s, u"q/d/2"_s}));
        const int first = swapped.children(find(swapped, u"p"_s))[0];
        const int second = swapped.children(find(swapped, u"q"_s))[0];
        swapped.apply({.folders = {{find(swapped, u"p"_s), {first}, {second}}, {find(swapped, u"q"_s), {second}, {first}}}});
        const DriveContents fresh = drive({u"p/"_s, u"p/d/"_s, u"p/d/2=q/d/2"_s, u"q/"_s, u"q/d/"_s, u"q/d/1=p/d/1"_s});
        QVERIFY(!swapped.rebased(fresh).differs_from_drive());
    }

    void a_rebased_list_needs_no_second_try() {
        Arrangement list(drive({u"a"_s, u"d/"_s}));
        list.apply(list.move({find(list, u"a"_s)}, find(list, u"d"_s), 0).change);
        const Arrangement kept = list.rebased(drive({u"d/"_s, u"d/a=a"_s}));
        QCOMPARE(text(kept), u"d(a)"_s);
        QVERIFY(!kept.differs_from_drive());
    }

    // Random changes, with Qt's own checks of the model behind each of them.
    void the_model_stays_whole() {
        constexpr int rounds = 400;
        DriveModel model;
        const QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        model.set_arrangement(Arrangement(drive({u"a"_s, u"b"_s, u"d/"_s, u"d/x"_s, u"d/y"_s, u"e/"_s, u"e/f/"_s,
                                                 u"s.flac"_s, u"e/s.ogg"_s, u"e/s.wav"_s, u".Trash-1000/"_s, u".Trash-1000/t"_s})));
        const QString before = text(model.arrangement());
        std::mt19937 random(seed); // NOLINT(bugprone-random-generator-seed): the same changes each run
        const auto any = [&random](std::size_t count) { return random() % count; };
        int converted = 0;
        for (int round = 0; round < rounds; ++round) {
            std::vector<int> shown = model.arrangement().shown_entries();
            std::erase(shown, top_entry);
            std::vector<int> folders{top_entry};
            std::ranges::copy_if(shown, std::back_inserter(folders), [&model](int entry) {
                return model.arrangement().entry(entry).folder && !model.arrangement().is_trash(entry);
            });
            const int target = folders[any(folders.size())];
            const int row = static_cast<int>(any(model.arrangement().children(target).size() + 2)) - 1;
            std::vector<int> chosen;
            std::ranges::sample(shown, std::back_inserter(chosen), 3, random);
            constexpr std::size_t kinds_of_change = 12;
            constexpr std::size_t redo_or_empty_kinds = 2;
            constexpr std::size_t add_kind = 0;
            constexpr std::size_t sort_kind = 1;
            constexpr std::size_t undo_kind = 2;
            constexpr std::size_t delete_kind = 3;
            constexpr std::size_t delete_more_kind = 4;
            constexpr std::size_t rename_kind = 5;
            constexpr std::size_t trash_or_redo_kind = 6;
            constexpr std::size_t number_kind = 7;
            constexpr std::size_t convert_kind = 8;
            switch (any(kinds_of_change)) {
            case add_kind:
                model.add(Incoming{{folder(u"n%1"_s.arg(round)), file(u"m"_s, 0), file(u"l"_s), file(u"s.mp3"_s)}, {}}, target, row,
                          DuplicatePolicy::leave_out);
                break;
            case sort_kind:
                model.sort_entries(target, SortKey::name);
                break;
            case undo_kind:
                model.undo_stack().undo();
                break;
            case delete_kind:
            case delete_more_kind:
                model.delete_entries({chosen.begin(), chosen.begin() + 1});
                break;
            case rename_kind:
                model.rename(chosen.front(), u"r%1"_s.arg(round));
                break;
            case trash_or_redo_kind:
                if (any(redo_or_empty_kinds) == 0) {
                    model.empty_trash();
                } else {
                    model.undo_stack().redo();
                }
                break;
            case number_kind:
                model.number_entries(target, any(2) == 0 ? Numbering::add : Numbering::remove);
                break;
            case convert_kind:
                converted += static_cast<int>(
                    model.convert(chosen, conversion_targets.at(any(conversion_targets.size()))).change.entries.size());
                break;
            default:
                model.move(chosen, target, row);
            }
            for (const int entry : model.arrangement().shown_entries()) {
                QCOMPARE(DriveModel::entry_of(model.index(model.index_of(entry).row(), 0, model.index_of(entry).parent())),
                         entry);
            }
            QVERIFY(check_plan(model.arrangement()));
        }
        QVERIFY(converted > 0);
        while (model.undo_stack().canUndo()) {
            model.undo_stack().undo();
        }
        QCOMPARE(text(model.arrangement()), before);
        while (model.undo_stack().canRedo()) {
            model.undo_stack().redo();
        }
        QVERIFY(text(model.arrangement()) != before);
    }

    void selections_follow_a_sort() {
        DriveModel model;
        model.set_arrangement(Arrangement(drive({u"b"_s, u"a"_s})));
        const QPersistentModelIndex index = model.index(0, 0);
        model.sort_entries(top_entry, SortKey::name);
        QCOMPARE(index.data().toString(), u"b"_s);
        QCOMPARE(index.row(), 1);
    }

    void shifts_neighbours() {
        DriveModel model;
        model.set_arrangement(Arrangement(drive({u"a"_s, u"b"_s, u"c"_s, u"d"_s})));
        const std::vector<int> two{find(model.arrangement(), u"c"_s), find(model.arrangement(), u"b"_s)};
        QVERIFY(model.can_shift(two, 1));
        model.shift(two, 1);
        QCOMPARE(text(model.arrangement()), u"a d b c"_s);
        QVERIFY(!model.can_shift(two, 1));
        model.shift(two, -1);
        model.shift(two, -1);
        QCOMPARE(text(model.arrangement()), u"b c a d"_s);
        QVERIFY(!model.can_shift(two, -1));
        QVERIFY(!model.can_shift({find(model.arrangement(), u"b"_s), find(model.arrangement(), u"a"_s)}, 1));
    }

    void takes_out_a_folder_with_what_is_in_it() {
        DriveModel model;
        const QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        model.set_arrangement(Arrangement(drive({u"a"_s})));
        model.add(Incoming{{folder(u"n"_s), file(u"m"_s, 0)}, {}}, top_entry, 0, DuplicatePolicy::leave_out);
        model.delete_entries({find(model.arrangement(), u"n"_s), find(model.arrangement(), u"m"_s)});
        QCOMPARE(text(model.arrangement()), u"a"_s);
        model.undo_stack().undo();
        QCOMPARE(text(model.arrangement()), u"n(m) a"_s);
    }

    void a_drag_over_a_new_list_moves_nothing() {
        DriveModel model;
        model.set_arrangement(Arrangement(drive({u"a"_s, u"b"_s})));
        const std::unique_ptr<QMimeData> dragged(model.mimeData({model.index(1, 0)}));
        model.set_arrangement(Arrangement(drive({u"b"_s})));
        QVERIFY(!model.dropMimeData(dragged.get(), Qt::MoveAction, 0, 0, {}));
    }

    void drops_go_where_they_may() {
        DriveModel model;
        model.set_arrangement(Arrangement(drive({u"a"_s, u"d/"_s, u".Trash-1000/"_s, u"b"_s})));
        const QModelIndex folder_index = model.index(1, 0);
        const QModelIndex trash = model.index(2, 0);
        const std::unique_ptr<QMimeData> dragged(model.mimeData({model.index(3, 0), model.index(0, 0)}));
        QVERIFY(model.canDropMimeData(dragged.get(), Qt::MoveAction, -1, -1, folder_index));
        QVERIFY(!model.canDropMimeData(dragged.get(), Qt::MoveAction, -1, -1, trash));
        QVERIFY(model.dropMimeData(dragged.get(), Qt::MoveAction, -1, -1, folder_index));
        QCOMPARE(text(model.arrangement()), u"d(a b) .Trash-1000()"_s);
        const std::unique_ptr<QMimeData> folder_dragged(model.mimeData({model.index(0, 0)}));
        QVERIFY(!model.canDropMimeData(folder_dragged.get(), Qt::MoveAction, 0, 0, model.index(0, 0)));
        DriveModel other;
        other.set_arrangement(Arrangement(drive({u"z"_s})));
        QVERIFY(!other.canDropMimeData(dragged.get(), Qt::MoveAction, 0, 0, {}));
        const QSignalSpy dropped(&model, &DriveModel::urls_dropped);
        QMimeData urls;
        urls.setUrls({QUrl::fromLocalFile(u"/x"_s)});
        QVERIFY(model.dropMimeData(&urls, Qt::CopyAction, 1, 0, {}));
        QCOMPARE(dropped.size(), 1);
        QCOMPARE(dropped.at(0).at(2).toInt(), 1);
        model.set_editable(false);
        QVERIFY(!model.canDropMimeData(&urls, Qt::CopyAction, 1, 0, {}));
    }

    void collects_what_can_be_copied() {
        if (geteuid() == 0) {
            QSKIP("a superuser reads every file");
        }
        const QTemporaryDir directory;
        const QDir dir(directory.path());
        QVERIFY(dir.mkpath(u"album/inner"_s));
        for (const char* name : {"album/10", "album/2", "album/inner/x", "single"}) {
            QFile file(dir.filePath(QString::fromLatin1(name)));
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write("abc"), 3);
        }
        QVERIFY(QFile::link(dir.filePath(u"album"_s), dir.filePath(u"album/circle"_s)));
        QVERIFY(QFile::link(dir.filePath(u"single"_s), dir.filePath(u"album/link"_s)));
        QVERIFY(QFile::setPermissions(dir.filePath(u"album/2"_s), {}));
        const auto path = [&dir](const QString& name) { return dir.filePath(name).toStdString(); };
        const Incoming incoming = collect({path(u"album/"_s), path(u"single"_s), path(u"missing"_s)}, {});
        QStringList names;
        for (const IncomingEntry& entry : incoming.entries) {
            names.append(entry.name + u'/' + QString::number(entry.parent));
        }
        QCOMPARE(names, (QStringList{u"album/-1"_s, u"single/-1"_s, u"10/0"_s, u"inner/0"_s, u"link/0"_s, u"x/3"_s}));
        QCOMPARE(incoming.left_out, (QStringList{u"missing"_s, u"2"_s}));
        // A link to a folder inside a dropped folder gets its own notice, not the "could not be read" of the rest.
        QCOMPARE(incoming.linked_folders, (QStringList{u"circle"_s}));
    }

    void deletes_what_is_on_the_drive_with_what_is_in_it() {
        Arrangement list(drive({u"a"_s, u"d/"_s, u"d/x"_s, u"d/y"_s, u"b"_s}));
        const auto change = list.delete_entries({find(list, u"d"_s)});
        QVERIFY(!change.empty());
        list.apply(change);
        // It stays in its place until the write, marked.
        QCOMPARE(text(list), u"a d(x y) b"_s);
        QCOMPARE(marks(list), (QStringList{u"d:Deleted"_s, u"x:Deleted"_s, u"y:Deleted"_s}));
        QVERIFY(list.is_deleted(find(list, u"y"_s)));
        QVERIFY(list.differs_from_drive());
        QVERIFY(list.has_deletions());
        QCOMPARE(list.deletions(), std::vector<int>{find(list, u"d"_s)});
        QCOMPARE(bytes_of(list).deleted_first, size_of(u"d/x"_s) + size_of(u"d/y"_s));
        const DrivePlan plan = list.write_plan();
        QCOMPARE(plan.front().children, (std::vector<int>{find(list, u"a"_s), find(list, u"b"_s)}));
        QVERIFY(plan[static_cast<std::size_t>(find(list, u"d"_s))].deleted);
        QVERIFY(check_plan(list));
        // Nothing is deleted twice, and what is chosen again changes nothing.
        QVERIFY(list.delete_entries({find(list, u"d"_s), find(list, u"x"_s)}).empty());
        list.take_back(change);
        QCOMPARE(text(list), u"a d(x y) b"_s);
        QVERIFY(!list.differs_from_drive());
        QVERIFY(marks(list).isEmpty());
        QVERIFY(!list.has_deletions());
    }

    void a_deleted_folder_is_no_place_for_anything() {
        Arrangement list(drive({u"a"_s, u"d/"_s, u"d/x"_s, u"e/"_s}));
        list.apply(list.delete_entries({find(list, u"d"_s)}));
        // Nothing moves out of it, or into it.
        QVERIFY(list.move({find(list, u"x"_s)}, top_entry, 0).change.empty());
        QVERIFY(list.move({find(list, u"a"_s)}, find(list, u"d"_s), 0).change.empty());
        QVERIFY(list.rename(find(list, u"d"_s), u"f"_s).empty());
        // A sort leaves its order alone.
        QVERIFY(list.sort(find(list, u"d"_s), SortKey::name).empty());
        // Its name is free for another.
        IncomingEntry again = file(u"d"_s);
        QCOMPARE(list.count_duplicates(Incoming{{again}, {}}, top_entry), 0);
        list.apply(list.add(Incoming{{again}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QCOMPARE(text(list), u"d a d(x) e()"_s);
        QVERIFY(check_plan(list));
    }

    void takes_new_entries_out_instead_of_deleting_them() {
        Arrangement list(drive({u"a"_s, u"d/"_s}));
        list.apply(list.add(Incoming{{file(u"n"_s), folder(u"f"_s), file(u"in"_s, 1)}, {}}, top_entry, 0,
                            DuplicatePolicy::leave_out));
        const int added = find(list, u"n"_s);
        const auto change = list.delete_entries({added, find(list, u"f"_s), find(list, u"a"_s)});
        QCOMPARE(change.entries.size(), std::size_t{1});
        QCOMPARE(change.folders.size(), std::size_t{1});
        list.apply(change);
        QCOMPARE(text(list), u"a d()"_s);
        QCOMPARE(list.deletions(), std::vector<int>{find(list, u"a"_s)});
    }

    void a_new_folder_holding_a_file_of_the_drive_is_deleted_with_it() {
        Arrangement list(drive({u"a"_s, u"b"_s}));
        list.apply(list.add(Incoming{{folder(u"f"_s)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        list.apply(list.move({find(list, u"a"_s)}, find(list, u"f"_s), 0).change);
        list.apply(list.delete_entries({find(list, u"f"_s)}));
        QCOMPARE(text(list), u"f(a) b"_s);
        QVERIFY(list.is_deleted(find(list, u"a"_s)));
        const DrivePlan plan = list.write_plan();
        QCOMPARE(plan.front().children, std::vector<int>{find(list, u"b"_s)});
        QVERIFY(check_plan(list));
    }

    void empties_the_trash_and_keeps_its_folder() {
        Arrangement list(drive({u"a"_s, u".Trash-1000/"_s, u".Trash-1000/t"_s, u".Trash-1000/u/"_s, u".Trash-1000/u/v"_s}));
        QVERIFY(list.has_trash_to_empty());
        QCOMPARE(list.trash_bytes(), size_of(u".Trash-1000/t"_s) + size_of(u".Trash-1000/u/v"_s));
        const auto change = list.empty_trash();
        list.apply(change);
        QVERIFY(!list.has_trash_to_empty());
        QCOMPARE(list.trash_bytes(), std::uintmax_t{0});
        const int trash = find(list, u".Trash-1000"_s);
        QVERIFY(!list.is_deleted(trash));
        QVERIFY(list.is_deleted(find_hidden(list, u"t"_s)));
        QVERIFY(list.is_deleted(find_hidden(list, u"v"_s)));
        QCOMPARE(list.mark(trash), Mark::inside);
        QVERIFY(list.delete_entries({trash}).empty());
        QCOMPARE(list.deletions().size(), std::size_t{2});
        QCOMPARE(list.deleted_counts().files, 2);
        QCOMPARE(list.deleted_counts().folders, 1);
        QVERIFY(check_plan(list));
        list.take_back(change);
        QVERIFY(list.has_trash_to_empty());
        // Delete on the trash itself empties it.
        QVERIFY(!list.delete_entries({trash}).empty());
        // A folder that is not at the top is no trash.
        const Arrangement other(drive({u"d/"_s, u"d/.Trash-1000/"_s, u"d/.Trash-1000/t"_s}));
        QVERIFY(!other.has_trash_to_empty());
    }

    // The two ways a trash is emptied: all of it deleted, and over a folder another drive is mounted on in it, where
    // only the emptied entry is marked, however deep in the trash it lies, the folders above it staying.
    void emptying_the_trash_refreshes_its_row_data() {
        QTest::addColumn<QStringList>("entries");
        QTest::addColumn<QString>("trash_name");
        QTest::addColumn<bool>("other_drive_last");
        QTest::newRow("a plain trash") << QStringList{u"a"_s, u".Trash-1000/"_s, u".Trash-1000/t"_s} << u".Trash-1000"_s
                                       << false;
        QTest::newRow("over a mounted folder")
            << QStringList{u"a"_s, u".Trash-1/"_s, u".Trash-1/d/"_s, u".Trash-1/d/f"_s, u".Trash-1/d/m/"_s}
            << u".Trash-1"_s << true;
    }

    // Emptying the trash refreshes the trash's own row, where its size is shown, not only the mark column.
    void emptying_the_trash_refreshes_its_row() {
        QFETCH(const QStringList, entries);
        QFETCH(const QString, trash_name);
        QFETCH(const bool, other_drive_last);
        DriveContents contents = drive(entries);
        if (other_drive_last) {
            contents.entries.back().other_drive = true;
        }
        DriveModel model;
        model.set_arrangement(Arrangement(contents));
        const int trash = find(model.arrangement(), trash_name);
        const QModelIndex trash_index = model.index_of(trash, DriveModel::name_column);
        const QSignalSpy changes(&model, &DriveModel::dataChanged);
        model.empty_trash();
        bool covered = false;
        for (const QList<QVariant>& one : changes) {
            const QModelIndex top_left = one.at(0).toModelIndex();
            const QModelIndex bottom_right = one.at(1).toModelIndex();
            if (top_left.parent() == trash_index.parent() && top_left.row() <= trash_index.row() &&
                trash_index.row() <= bottom_right.row() && top_left.column() <= DriveModel::name_column &&
                DriveModel::name_column <= bottom_right.column()) {
                covered = true;
            }
        }
        QVERIFY(covered);
    }

    void renames_by_the_rules_of_the_drive() {
        Arrangement list(drive({u"a"_s, u"b"_s, u"d/"_s, u"d/x"_s, u".Trash-1000/"_s}));
        const int a = find(list, u"a"_s);
        QCOMPARE(list.name_problem(a, u"c.mp3"_s), NameProblem::none);
        QCOMPARE(list.name_problem(a, QString()), NameProblem::empty);
        QCOMPARE(list.name_problem(a, u"c:d"_s), NameProblem::character);
        QCOMPARE(list.name_problem(a, u"c."_s), NameProblem::end);
        QCOMPARE(list.name_problem(a, QString(too_long_name_size, u'x')), NameProblem::too_long);
        QCOMPARE(list.name_problem(a, u"tidystk1"_s), NameProblem::reserved);
        // Where the write makes its copies: in the top folder only.
        for (const QString& name : {u"tidystk3"_s, u"TIDYSTK4"_s, u"TIDYSTK5"_s, u"TIDYSTK.TMP"_s}) {
            QCOMPARE(list.name_problem(a, name), NameProblem::reserved);
            QCOMPARE(list.name_problem(find(list, u"x"_s), name), NameProblem::none);
        }
        QCOMPARE(list.name_problem(a, u"BOOTMGR"_s), NameProblem::reserved);
        QCOMPARE(list.name_problem(a, u"b"_s), NameProblem::taken);
        QCOMPARE(list.name_problem(a, u"B"_s), NameProblem::taken);
        QCOMPARE(list.name_problem(a, u"D"_s), NameProblem::taken);
        // Its own name in another case is its own to take.
        QCOMPARE(list.name_problem(a, u"A"_s), NameProblem::none);
        // The same name in another folder is no clash.
        QCOMPARE(list.name_problem(find(list, u"x"_s), u"a"_s), NameProblem::none);
        // A folder with such a name would be taken for a trash.
        QCOMPARE(list.name_problem(find(list, u"d"_s), u".Trash-7"_s), NameProblem::reserved);
        QCOMPARE(list.name_problem(a, u".Trash-7"_s), NameProblem::none);
        QVERIFY(list.rename(find(list, u".Trash-1000"_s), u"t"_s).empty());
        QVERIFY(list.rename(a, u"b"_s).empty());
        QVERIFY(list.rename(a, u"a"_s).empty());
        const auto change = list.rename(a, u"c.mp3"_s);
        QCOMPARE(change.entries.size(), std::size_t{1});
        list.apply(change);
        QCOMPARE(text(list), u"c.mp3 b d(x) .Trash-1000()"_s);
        QCOMPARE(marks(list), QStringList{u"c.mp3:Renamed"_s});
        QVERIFY(list.is_audio(a));
        QVERIFY(list.differs_from_drive());
        // The name it had is free for another.
        QCOMPARE(list.name_problem(find(list, u"b"_s), u"a"_s), NameProblem::none);
        QVERIFY(check_plan(list));
        list.take_back(change);
        QCOMPARE(text(list), u"a b d(x) .Trash-1000()"_s);
        QVERIFY(!list.is_audio(a));
        QVERIFY(!list.differs_from_drive());
        // A name that another entry goes from is free.
        list.apply(list.delete_entries({find(list, u"b"_s)}));
        QCOMPARE(list.name_problem(a, u"b"_s), NameProblem::none);
    }

    void a_rename_never_makes_a_boot_file() {
        const Arrangement list(drive({u"x/"_s, u"x/BOOT/"_s, u"x/BOOT/BOOTX64.EFI"_s, u"y"_s}));
        QCOMPARE(list.name_problem(find(list, u"x"_s), u"EFI"_s), NameProblem::boot_file);
        QVERIFY(list.rename(find(list, u"x"_s), u"EFI"_s).empty());
        QCOMPARE(list.name_problem(find(list, u"x"_s), u"efi2"_s), NameProblem::none);
        // Not as the file of a folder that is not there.
        QCOMPARE(list.name_problem(find(list, u"BOOT"_s), u"EFI"_s), NameProblem::none);
    }

    void numbers_the_names_in_the_order_of_the_list() {
        Arrangement list(drive({u"b.mp3"_s, u"a.mp3"_s, u"d/"_s, u"d/y"_s, u"d/x"_s, u".Trash-1000/"_s, u"gone"_s}));
        list.apply(list.delete_entries({find(list, u"gone"_s)}));
        const Arrangement::Numbered numbered = list.number(top_entry, Numbering::add);
        QVERIFY(numbered.refused.empty());
        list.apply(numbered.change);
        // Folders as the list has them, the trash and the deleted left out, a folder's files by their own run.
        QCOMPARE(text(list), u"01 b.mp3 02 a.mp3 03 d(01 y 02 x) .Trash-1000() gone"_s);
        QCOMPARE(marks(list), QStringList({u"01 b.mp3:Renamed"_s, u"02 a.mp3:Renamed"_s, u"03 d:Renamed"_s,
                                           u"gone:Deleted"_s, u"01 y:Renamed"_s, u"02 x:Renamed"_s}));
        QVERIFY(check_plan(list));
        // Replaced, not stacked: the same list gets the same names, and a new order gets new numbers.
        QVERIFY(list.number(top_entry, Numbering::add).change.empty());
        list.apply(list.move({find(list, u"01 b.mp3"_s)}, top_entry, 2).change);
        QCOMPARE(text(list), u"02 a.mp3 01 b.mp3 03 d(01 y 02 x) .Trash-1000() gone"_s);
        list.apply(list.number(top_entry, Numbering::add).change);
        QCOMPARE(text(list), u"01 a.mp3 02 b.mp3 03 d(01 y 02 x) .Trash-1000() gone"_s);
    }

    void a_number_goes_to_one_folder_when_it_is_chosen() {
        Arrangement list(drive({u"a"_s, u"d/"_s, u"d/y"_s, u"d/x"_s}));
        list.apply(list.number(find(list, u"d"_s), Numbering::add).change);
        QCOMPARE(text(list), u"a d(01 y 02 x)"_s);
    }

    void takes_off_only_numbers_of_its_own() {
        Arrangement list(drive({u"99 Luftballons.mp3"_s, u"Song.mp3"_s, u"03 Other.mp3"_s}));
        // A song's own number is no number of ours, in the list of a drive and after numbering too.
        QVERIFY(list.number(top_entry, Numbering::remove).change.empty());
        list.apply(list.number(top_entry, Numbering::add).change);
        QCOMPARE(text(list), u"01 99 Luftballons.mp3 02 Song.mp3 03 03 Other.mp3"_s);
        list.apply(list.number(top_entry, Numbering::remove).change);
        QCOMPARE(text(list), u"99 Luftballons.mp3 Song.mp3 03 Other.mp3"_s);
        QVERIFY(!list.differs_from_drive());
    }

    void takes_a_whole_run_off_after_the_drive_was_read_again() {
        Arrangement list(drive({u"01 b"_s, u"02 a"_s, u"03 d/"_s, u"03 d/01 y"_s, u"03 d/02 x"_s}));
        list.apply(list.number(top_entry, Numbering::remove).change);
        QCOMPARE(text(list), u"b a d(y x)"_s);
        // A new order of a numbered folder gets new numbers, not more of them.
        Arrangement again(drive({u"01 b"_s, u"02 a"_s}));
        again.apply(again.move({find(again, u"02 a"_s)}, top_entry, 0).change);
        again.apply(again.number(top_entry, Numbering::add).change);
        QCOMPARE(text(again), u"01 a 02 b"_s);
        // A gap is a file deleted since, but numbers far beyond the count are the user's own.
        const Arrangement gap(drive({u"01 b"_s, u"03 a"_s}));
        QCOMPARE(gap.number(top_entry, Numbering::remove).change.entries.size(), std::size_t{2});
        const Arrangement far(drive({u"01 b"_s, u"99 a"_s}));
        QVERIFY(far.number(top_entry, Numbering::remove).change.empty());
        // Album folders named by their years: the width is not what number() writes for a count near the folder's, so
        // the years are the names' own, not numbers of ours.
        const Arrangement albums(drive({u"Artist/"_s, u"Artist/1987 First/"_s, u"Artist/1989 Second/"_s,
                                         u"Artist/1990 Third/"_s}));
        const int artist = find(albums, u"Artist"_s);
        QVERIFY(albums.number(artist, Numbering::remove).change.empty());
        Arrangement renumbered(albums);
        renumbered.apply(renumbered.number(find(renumbered, u"Artist"_s), Numbering::add).change);
        QCOMPARE(text(renumbered), u"Artist(01 1987 First() 02 1989 Second() 03 1990 Third())"_s);
        // Date files, the same: no width number() writes here, and values far beyond the count.
        const Arrangement dates(drive({u"20240101 News.mp3"_s, u"20240102 News.mp3"_s}));
        QVERIFY(dates.number(top_entry, Numbering::remove).change.empty());
        Arrangement renumbered_dates(dates);
        renumbered_dates.apply(renumbered_dates.number(top_entry, Numbering::add).change);
        QCOMPARE(text(renumbered_dates), u"01 20240101 News.mp3 02 20240102 News.mp3"_s);
        // A run of the right width but far beyond the count is the user's own too.
        const Arrangement far_run(drive({u"50 a"_s, u"51 b"_s, u"52 c"_s}));
        QVERIFY(far_run.number(top_entry, Numbering::remove).change.empty());
    }

    void a_number_of_ours_goes_when_the_run_is_broken() {
        Arrangement list(drive({u"a"_s, u"b"_s, u"c"_s}));
        list.apply(list.number(top_entry, Numbering::add).change);
        list.apply(list.delete_entries({find(list, u"02 b"_s)}));
        list.apply(list.number(top_entry, Numbering::remove).change);
        // What was deleted stays in the list, marked, with its number.
        QCOMPARE(text(list), u"a 02 b c"_s);
        // A name typed over a number is its owner's.
        Arrangement typed(drive({u"a"_s, u"b"_s}));
        typed.apply(typed.number(top_entry, Numbering::add).change);
        typed.apply(typed.rename(find(typed, u"01 a"_s), u"50 a"_s));
        typed.apply(typed.number(top_entry, Numbering::remove).change);
        QCOMPARE(text(typed), u"50 a b"_s);
    }

    void numbering_and_undo_leave_nothing_behind() {
        Arrangement list(drive({u"a"_s, u"b"_s, u"c"_s}));
        const Arrangement::Change change = list.number(top_entry, Numbering::add).change;
        list.apply(change);
        list.take_back(change);
        QCOMPARE(text(list), u"a b c"_s);
        QVERIFY(!list.differs_from_drive());
        // Taken back, the names are the drive's own again: no number of ours is left to take off.
        QVERIFY(list.number(top_entry, Numbering::remove).change.empty());
    }

    void a_name_that_cannot_take_a_number_stays_as_it_is() {
        const QString long_name(too_long_name_size - number_prefix_size, u'x');
        Arrangement list(drive({u"a"_s, long_name, u"01 a"_s}));
        const Arrangement::Numbered numbered = list.number(top_entry, Numbering::add);
        QCOMPARE(numbered.refused.size(), std::size_t{1});
        QCOMPARE(numbered.refused[0].second, NameProblem::too_long);
        list.apply(numbered.change);
        // A number of the user's own is kept, and another put before it.
        QCOMPARE(text(list), u"01 a %1 03 01 a"_s.arg(long_name));
        QVERIFY(check_plan(list));
        // The same without the number: "01 a" and "02 a" are one name.
        const Arrangement run(drive({u"01 a"_s, u"02 a"_s}));
        const Arrangement::Numbered off = run.number(top_entry, Numbering::remove);
        QCOMPARE(off.refused.size(), std::size_t{1});
        QCOMPARE(off.refused[0].second, NameProblem::taken);
        QCOMPARE(off.change.entries.size(), std::size_t{1});
    }

    // The drive read again in a later session: nothing is remembered but the names.
    void numbers_are_replaced_not_stacked_after_a_drive_is_read_again() {
        // A file added to a numbered folder, one deleted, one that could not take its number.
        Arrangement added(drive({u"01 a"_s, u"02 b"_s, u"03 c"_s, u"d.mp3"_s}));
        added.apply(added.number(top_entry, Numbering::add).change);
        QCOMPARE(text(added), u"01 a 02 b 03 c 04 d.mp3"_s);
        Arrangement deleted(drive({u"01 a"_s, u"02 b"_s, u"03 c"_s}));
        deleted.apply(deleted.delete_entries({find(deleted, u"02 b"_s)}));
        deleted.apply(deleted.number(top_entry, Numbering::add).change);
        QCOMPARE(text(deleted), u"01 a 02 b 02 c"_s);
        // A folder of one entry.
        Arrangement alone(drive({u"d/"_s, u"d/01 y"_s}));
        const int folder_of_one = find(alone, u"d"_s);
        QVERIFY(alone.number(folder_of_one, Numbering::add).change.empty());
        alone.apply(alone.number(folder_of_one, Numbering::remove).change);
        QCOMPARE(text(alone), u"d(y)"_s);
        // Two of one number: one of them is a song's own. Early files deleted: the rest of the run is still ours.
        const Arrangement twice(drive({u"01 a"_s, u"02 b"_s, u"03 c"_s, u"02 Song"_s}));
        QCOMPARE(twice.number(top_entry, Numbering::remove).change.entries.size(), std::size_t{3});
        Arrangement late(drive({u"08 a"_s, u"09 b"_s, u"10 c"_s}));
        late.apply(late.number(top_entry, Numbering::add).change);
        QCOMPARE(text(late), u"01 a 02 b 03 c"_s);
        // A song of its own number among numbered names is not taken for a number.
        Arrangement own(drive({u"01 a"_s, u"02 b"_s, u"99 Luftballons.mp3"_s}));
        own.apply(own.number(top_entry, Numbering::add).change);
        QCOMPARE(text(own), u"01 a 02 b 03 99 Luftballons.mp3"_s);
    }

    void numbering_leaves_a_name_in_a_code_of_its_own_as_it_is() {
        Arrangement list(drive({u"a"_s, u"b"_s}));
        const int entry_number = find(list, u"a"_s);
        list.set_entry(entry_number, "caf\xe9.mp3", false);
        QVERIFY(list.number(top_entry, Numbering::remove).change.empty());
        // It cannot be shown as a name, so it is not renamed behind the user's back.
        const Arrangement::Numbered numbered = list.number(top_entry, Numbering::add);
        QCOMPARE(numbered.refused.size(), std::size_t{1});
        list.apply(numbered.change);
        QCOMPARE(list.entry(entry_number).name, std::string("caf\xe9.mp3"));
    }

    void a_refused_folder_name_does_not_refuse_the_names_under_it() {
        Arrangement list(drive({u"01 EFI/"_s, u"01 EFI/01 BOOT/"_s, u"01 EFI/01 BOOT/01 BOOTX64.EFI"_s,
                                u"01 EFI/01 BOOT/02 x"_s, u"01 EFI/02 y"_s, u"02 b"_s}));
        const Arrangement::Numbered numbered = list.number(top_entry, Numbering::remove);
        QCOMPARE(numbered.refused.size(), std::size_t{1});
        list.apply(numbered.change);
        QCOMPARE(text(list), u"01 EFI(BOOT(BOOTX64.EFI x) y) b"_s);
    }

    void numbering_never_makes_a_boot_file() {
        Arrangement list(drive({u"01 EFI/"_s, u"01 EFI/BOOT/"_s, u"01 EFI/BOOT/BOOTX64.EFI"_s, u"02 b"_s}));
        const Arrangement::Numbered numbered = list.number(top_entry, Numbering::remove);
        QCOMPARE(numbered.refused.size(), std::size_t{1});
        QCOMPARE(numbered.refused[0].second, NameProblem::boot_file);
        list.apply(numbered.change);
        QCOMPARE(text(list), u"01 EFI(BOOT(BOOTX64.EFI)) b"_s);
    }

    void marks_a_moved_and_renamed_entry_once() {
        Arrangement list(drive({u"a"_s, u"b"_s, u"c"_s}));
        list.apply(list.rename(find(list, u"c"_s), u"z"_s));
        list.apply(list.move({find(list, u"z"_s)}, top_entry, 0).change);
        QCOMPARE(marks(list), QStringList{u"z:Moved and renamed"_s});
        // Gone entries leave no gap that the others would have moved over.
        Arrangement gap(drive({u"a"_s, u"b"_s, u"c"_s}));
        gap.apply(gap.delete_entries({find(gap, u"b"_s)}));
        QCOMPARE(marks(gap), QStringList{u"b:Deleted"_s});
    }

    void nothing_is_added_to_a_deleted_folder() {
        Arrangement list(drive({u"d/"_s, u"d/x"_s, u"b"_s}));
        list.apply(list.delete_entries({find(list, u"d"_s)}));
        QVERIFY(list.add(Incoming{{file(u"new"_s)}, {}}, find(list, u"d"_s), 0, DuplicatePolicy::leave_out).empty());
        QCOMPARE(text(list), u"d(x) b"_s);
    }

    void asks_about_the_files_of_the_drive_in_a_deleted_new_folder() {
        Arrangement list(drive({u"a"_s, u"b"_s}));
        list.apply(list.add(Incoming{{folder(u"f"_s)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        list.apply(list.move({find(list, u"a"_s)}, find(list, u"f"_s), 0).change);
        list.apply(list.delete_entries({find(list, u"f"_s)}));
        QCOMPARE(list.deletions(), std::vector<int>{find(list, u"a"_s)});
        QCOMPARE(list.path_on_drive(find(list, u"a"_s)), u"a"_s);
        QCOMPARE(list.deleted_counts().files, 1);
        QCOMPARE(list.deleted_counts().folders, 0);
        QCOMPARE(bytes_of(list).new_files, std::uintmax_t{0});
        QCOMPARE(files_to_copy(list), 0);
    }

    void a_folder_called_like_a_trash_cannot_come_to_the_top() {
        Arrangement list(drive({u"x/"_s, u"x/.Trash-1/"_s, u"x/.Trash-1/f"_s, u"y"_s}));
        const Arrangement::Move moved = list.move({find(list, u".Trash-1"_s)}, top_entry, 0);
        QVERIFY(moved.change.empty());
        list.apply(list.add(Incoming{{folder(u".Trash"_s)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QVERIFY(!list.has_trash_to_empty());
        // The name got a sign added, so the folder is not taken for the trash.
        const int added = find(list, u".Trash_"_s);
        QVERIFY(added >= 0);
        QVERIFY(!list.is_trash(added));
    }

    void a_name_given_in_a_new_folder_is_kept_over_a_changed_drive() {
        Arrangement list(drive({u"p/"_s, u"p/a"_s, u"p/x"_s}));
        list.apply(list.add(Incoming{{folder(u"n"_s)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        list.apply(list.move({find(list, u"x"_s)}, find(list, u"n"_s), 0).change);
        list.apply(list.rename(find(list, u"x"_s), u"a"_s));
        const Arrangement kept = list.rebased(drive({u"p/"_s, u"p/a"_s, u"p/x"_s, u"p/other"_s}));
        QCOMPARE(find(kept, u"a"_s) >= 0, true);
        QCOMPARE(text(kept), u"n(a) p(a other)"_s);
        QVERIFY(check_plan(kept));
    }

    void names_taken_in_turn_are_never_held_twice_over_a_changed_drive() {
        Arrangement list(drive({u"a"_s, u"b"_s}));
        list.apply(list.rename(find(list, u"b"_s), u"c"_s));
        list.apply(list.rename(find(list, u"a"_s), u"b"_s));
        const Arrangement kept = list.rebased(drive({u"a"_s, u"b"_s, u"c"_s}));
        const QStringList names = listed(kept);
        QCOMPARE(QSet<QString>(names.begin(), names.end()).size(), names.size());
        QVERIFY(check_plan(kept));
    }

    void a_file_moved_into_a_new_folder_leaves_its_old_folder_deleted_over_a_changed_drive() {
        const DriveContents before = drive({u"Old/"_s, u"Old/song"_s, u"Old/x"_s});
        Arrangement list(before);
        list.apply(list.add(Incoming{{folder(u"New"_s)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        list.apply(list.move({find(list, u"song"_s)}, find(list, u"New"_s), 0).change);
        list.apply(list.delete_entries({find(list, u"Old"_s)}));
        const Arrangement kept = list.rebased(before);
        QVERIFY(kept.is_deleted(find(kept, u"Old"_s)));
        QCOMPARE(text(kept), u"New(song) Old(x)"_s);
    }

    // A converted song takes the room of its converted copy, by its length; an original it replaces is freed at the end.
    void counts_a_converted_song_at_its_likely_size() {
        DriveContents contents = drive({u"a.flac"_s, u"b.flac"_s});
        contents.entries[1].size = size_of_a_song;
        Arrangement list(contents);
        IncomingEntry added = file(u"c.flac"_s);
        added.size = size_of_a_song;
        list.apply(list.add(Incoming{{added}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        list.apply(list.convert({find(list, u"a.flac"_s), find(list, u"c.flac"_s)}, AudioFormat::mp3).change);
        // Before the tags are read: at the source's size.
        QCOMPARE(bytes_of(list).new_files, 2 * size_of_a_song);
        for (const QString& name : {u"a.mp3"_s, u"c.mp3"_s}) {
            list.set_tags(find(list, name), AudioTags{.format = AudioFormat::flac, .length = song_length});
        }
        QCOMPARE(bytes_of(list).new_files, 2 * mp3_of_the_song);
        QCOMPARE(bytes_of(list).deleted_after, size_of_a_song);
        QCOMPARE(bytes_of(list).deleted_first, std::uintmax_t{0});
        // One that states a length no song of its size has.
        list.set_tags(find(list, u"b.flac"_s), AudioTags{.format = AudioFormat::flac, .length = song_length});
        list.apply(list.convert({find(list, u"b.flac"_s)}, AudioFormat::mp3).change);
        QCOMPARE(bytes_of(list).new_files, 2 * mp3_of_the_song + mp3_of_the_song / song_length.count());
        // A deleted file whose name the converted copy takes goes only once that is whole.
        Arrangement replacing(drive({u"a.mp3"_s, u"a.flac"_s, u"d/"_s, u"d/a.mp3"_s}));
        replacing.apply(replacing.delete_entries({find(replacing, u"a.mp3"_s), find(replacing, u"d"_s)}));
        replacing.apply(replacing.convert({find(replacing, u"a.flac"_s)}, AudioFormat::mp3).change);
        QCOMPARE(bytes_of(replacing).deleted_after, size_of(u"a.mp3"_s) + size_of(u"a.flac"_s));
        QCOMPARE(bytes_of(replacing).deleted_first, size_of(u"d/a.mp3"_s));
    }

    // The Size column: what the write leaves, so a converted song at its likely size, in its folders too.
    void lists_a_converted_song_at_its_likely_size() {
        DriveModel model;
        const QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        DriveContents contents = drive({u"d/"_s, u"d/a.flac"_s, u"d/b"_s});
        contents.entries[2].size = size_of_a_song;
        model.set_arrangement(Arrangement(contents));
        const Arrangement& list = model.arrangement();
        const int album = find(list, u"d"_s);
        const int song = find(list, u"a.flac"_s);
        QCOMPARE(song, 2);
        model.convert({song}, AudioFormat::mp3);
        QCOMPARE(list.listed_size(album), size_of_a_song + size_of(u"d/b"_s));
        QList<int> resized;
        connect(&model, &DriveModel::dataChanged, this, [&resized](const QModelIndex& first, const QModelIndex& last) {
            if (first.column() <= DriveModel::size_column && last.column() >= DriveModel::size_column) {
                resized.append(DriveModel::entry_of(first));
            }
        });
        model.set_tags(song, AudioTags{.format = AudioFormat::flac, .length = song_length});
        QCOMPARE(resized, (QList<int>{song, album}));
        QCOMPARE(list.listed_size(song), mp3_of_the_song);
        QCOMPARE(list.listed_size(album), mp3_of_the_song + size_of(u"d/b"_s));
        QCOMPARE(model.index_of(song, DriveModel::size_column).data().toString(), file_size_text(mp3_of_the_song));
        // By the settings the write takes.
        ConversionSettings settings;
        settings.of(AudioFormat::mp3).kilobits = default_kilobits / 2;
        resized.clear();
        model.set_conversion_settings(settings);
        QVERIFY(resized.contains(song));
        QCOMPARE(model.index_of(song, DriveModel::size_column).data().toString(), file_size_text(mp3_of_the_song / 2));
        // To be deleted, it takes what it takes on the drive now.
        model.delete_entries({album});
        QCOMPARE(list.listed_size(album), size_of_a_song + size_of(u"d/b"_s));
    }

    // Qt takes a tooltip that looks like HTML for that.
    void a_tooltip_shows_a_name_as_it_is() {
        DriveModel model;
        model.set_arrangement(Arrangement(drive({u"a.mp3"_s})));
        const QString original = u"Song <i>live</i> & more.mp3"_s;
        model.add(Incoming{{file(original)}, {}}, top_entry, 0, DuplicatePolicy::leave_out);
        const int song = model.arrangement().children(top_entry)[0];
        const auto shown = [&model](int entry, int column) {
            const QString tip = model.index_of(entry, column).data(Qt::ToolTipRole).toString();
            QTextDocument document;
            if (Qt::mightBeRichText(tip)) {
                document.setHtml(tip);
            } else {
                document.setPlainText(tip);
            }
            return document.toPlainText().replace(QChar::Nbsp, u' ');
        };
        QVERIFY(shown(song, DriveModel::name_column).contains(original));
        // What it was called says nothing about its size or date.
        for (int column = 0; column < model.columnCount(); ++column) {
            QVERIFY(column == DriveModel::name_column || !shown(song, column).contains(original));
        }
        const QString title = u"<img src=\"/a.png\"> <b>one</b>"_s;
        const int plain = find(model.arrangement(), u"a.mp3"_s);
        model.set_tags(plain, AudioTags{.title = title});
        QCOMPARE(shown(plain, DriveModel::title_column), title);
        // One that does not look like HTML is left as it is.
        QCOMPARE(model.index_of(plain, DriveModel::name_column).data(Qt::ToolTipRole).toString(), u"a.mp3"_s);
    }

    void counts_the_room_of_a_replaced_file_for_the_end_only() {
        Arrangement list(drive({u"a"_s, u"b"_s}));
        list.apply(list.delete_entries({find(list, u"a"_s), find(list, u"b"_s)}));
        list.apply(list.add(Incoming{{file(u"a"_s)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QCOMPARE(bytes_of(list).deleted_after, size_of(u"a"_s));
        QCOMPARE(bytes_of(list).deleted_first, size_of(u"b"_s));
    }

    void a_name_that_is_no_audio_files_shows_no_tags_and_gets_them_back() {
        Arrangement list(drive({u"song.mp3"_s}));
        const int song = find(list, u"song.mp3"_s);
        list.set_tags(song, AudioTags{});
        QVERIFY(list.tags(song).has_value());
        const Arrangement::Change change = list.rename(song, u"song.txt"_s);
        list.apply(change);
        QVERIFY(!list.tags(song).has_value());
        list.take_back(change);
        QVERIFY(list.tags(song).has_value());
    }

    void keeps_deletions_and_names_over_a_changed_drive() {
        Arrangement list(drive({u"a"_s, u"b"_s, u"c"_s, u"d/"_s, u"d/x"_s, u"d/y"_s}));
        list.apply(list.delete_entries({find(list, u"a"_s), find(list, u"d"_s)}));
        list.apply(list.rename(find(list, u"b"_s), u"bee"_s));
        // Nothing is done yet.
        Arrangement kept = list.rebased(drive({u"a"_s, u"b"_s, u"c"_s, u"d/"_s, u"d/x"_s, u"d/y"_s}));
        QCOMPARE(text(kept), u"a bee c d(x y)"_s);
        QCOMPARE(kept.deletions().size(), std::size_t{2});
        QVERIFY(check_plan(kept));
        // A part of it was written: a and x are gone, b has its name.
        kept = list.rebased(drive({u"bee=b"_s, u"c"_s, u"d/"_s, u"d/y"_s}));
        QCOMPARE(text(kept), u"bee c d(y)"_s);
        QVERIFY(kept.is_deleted(find(kept, u"y"_s)));
        QVERIFY(kept.is_deleted(find(kept, u"d"_s)));
        QVERIFY(!kept.is_deleted(find(kept, u"c"_s)));
        QVERIFY(check_plan(kept));
    }

    // Stopped after the new folder took the deleted one's place.
    void a_folder_that_replaced_a_deleted_one_is_not_taken_for_it() {
        const DriveContents before = drive({u"d/"_s, u"d/x"_s});
        Arrangement list(before);
        list.apply(list.delete_entries({find(list, u"d"_s)}));
        list.apply(list.add(Incoming{{folder(u"d"_s), file(u"x"_s, 0), file(u"y"_s, 0)}, {}}, top_entry, 1,
                            DuplicatePolicy::leave_out));
        const QString wanted = text(list);
        QCOMPARE(wanted, u"d(x) d(x y)"_s);
        DriveContents replaced = drive({u"d/"_s, u"d/x"_s, u"d/y"_s});
        // The entries of the new folder "d" start right after it.
        constexpr std::size_t first_copied = 2;
        for (std::size_t copied = first_copied; copied < replaced.entries.size(); ++copied) {
            replaced.entries[copied].size = size_of_new;
            replaced.entries[copied].modified = time_of_new;
        }
        const Arrangement done = list.rebased(replaced);
        QCOMPARE(text(done), u"d(x y)"_s);
        QVERIFY(!done.has_deletions());
        QVERIFY(!done.differs_from_drive());
        QVERIFY(check_plan(done));
        // Nothing is done yet: the old folder is still the deleted one.
        const Arrangement kept = list.rebased(before);
        QCOMPARE(text(kept), wanted);
        QVERIFY(kept.is_deleted(kept.children(top_entry).front()));
        QCOMPARE(files_to_copy(kept), 2);
        QVERIFY(check_plan(kept));
    }

    // Equal files: one was deleted, and the other has its name by now. It is the one that stays.
    void a_file_that_took_its_deleted_twins_name_is_not_deleted() {
        const DriveContents before = drive({u"song"_s, u"song (2)=song"_s, u"z"_s});
        Arrangement list(before);
        const int copy = find(list, u"song (2)"_s);
        list.apply(list.delete_entries({find(list, u"song"_s)}));
        list.apply(list.rename(copy, u"song"_s));
        const Arrangement done = list.rebased(drive({u"song"_s, u"z"_s}));
        QCOMPARE(text(done), u"song z"_s);
        QVERIFY(!done.differs_from_drive());
        // Nothing is done yet: both are there, and the first goes.
        const Arrangement kept = list.rebased(before);
        QCOMPARE(kept.deletions(), std::vector<int>{1});
        QCOMPARE(text(kept), u"song song z"_s);
        QVERIFY(check_plan(kept));
        // Deleted, not renamed yet.
        const Arrangement halfway = list.rebased(drive({u"song (2)=song"_s, u"z"_s}));
        QCOMPARE(text(halfway), u"song z"_s);
        QVERIFY(!halfway.has_deletions());
        // The name was given to the deleted one first: it never had it on the drive.
        Arrangement renamed(before);
        renamed.apply(renamed.rename(find(renamed, u"song"_s), u"tune"_s));
        renamed.apply(renamed.delete_entries({find(renamed, u"tune"_s)}));
        renamed.apply(renamed.rename(copy, u"tune"_s));
        const Arrangement tune = renamed.rebased(drive({u"tune=song"_s, u"z"_s}));
        QCOMPARE(text(tune), u"tune z"_s);
        QVERIFY(!tune.differs_from_drive());
    }

    void a_file_moved_to_its_deleted_twins_place_is_not_deleted() {
        const DriveContents before = drive({u"song"_s, u"Album/"_s, u"Album/song=song"_s});
        constexpr int in_album = 3;
        Arrangement list(before);
        list.apply(list.delete_entries({find(list, u"song"_s)}));
        list.apply(list.move({in_album}, top_entry, 0).change);
        const Arrangement done = list.rebased(drive({u"song"_s, u"Album/"_s}));
        QCOMPARE(text(done), u"song Album()"_s);
        QVERIFY(!done.differs_from_drive());
        const Arrangement kept = list.rebased(before);
        QCOMPARE(kept.deletions(), std::vector<int>{1});
        QVERIFY(check_plan(kept));
    }

    void a_folder_that_took_its_deleted_twins_name_is_not_deleted() {
        const DriveContents before = drive({u"Album/"_s, u"Album/1"_s, u"Album/2"_s, u"Album (2)/"_s,
                                            u"Album (2)/1=Album/1"_s, u"Album (2)/2=Album/2"_s});
        Arrangement list(before);
        const int copy = find(list, u"Album (2)"_s);
        list.apply(list.delete_entries({find(list, u"Album"_s)}));
        list.apply(list.rename(copy, u"Album"_s));
        list.apply(list.add(Incoming{{file(u"3"_s)}, {}}, copy, -1, DuplicatePolicy::leave_out));
        const Arrangement done = list.rebased(drive({u"Album/"_s, u"Album/1"_s, u"Album/2"_s}));
        QCOMPARE(text(done), u"Album(1 2 3)"_s);
        QVERIFY(!done.has_deletions());
        QCOMPARE(files_to_copy(done), 1);
        // Nothing is done yet.
        const Arrangement kept = list.rebased(before);
        QCOMPARE(kept.deletions(), std::vector<int>{1});
        QCOMPARE(text(kept), text(list));
        QVERIFY(check_plan(kept));
        // A new folder has the renamed one's old name by now, with files of the same names and sizes.
        list.apply(list.add(Incoming{{folder(u"Album (2)"_s), file(u"1"_s, 0)}, {}}, top_entry, -1,
                            DuplicatePolicy::leave_out));
        DriveContents replaced = drive({u"Album/"_s, u"Album/1"_s, u"Album/2"_s, u"Album (2)/"_s, u"Album (2)/1=Album/1"_s});
        replaced.entries.back().modified = time_of_new;
        const Arrangement both = list.rebased(replaced);
        QVERIFY(!both.has_deletions());
        QCOMPARE(find(both, u"Album"_s), 1);
        QCOMPARE(both.name(both.children(1).back()), u"3"_s);
        QVERIFY(check_plan(both));
    }

    // Stopped behind the copy into a new folder that has the old name of a renamed one: each is told by what it holds, also
    // where the folder they are in was renamed too, or the renamed one took the name of a deleted one.
    void a_renamed_folder_is_not_taken_for_the_new_one_of_its_old_name() {
        const auto copied = [](DriveContents contents) {
            contents.entries.back().size = size_of_new;
            contents.entries.back().modified = time_of_new;
            return contents;
        };
        Arrangement inner(drive({u"P/"_s, u"P/d/"_s}));
        const int parent = find(inner, u"P"_s);
        inner.apply(inner.rename(find(inner, u"d"_s), u"e"_s));
        inner.apply(inner.rename(parent, u"Q"_s));
        inner.apply(inner.add(Incoming{{folder(u"d"_s), file(u"f"_s, 0)}, {}}, parent, -1, DuplicatePolicy::leave_out));
        const Arrangement in_parent = inner.rebased(copied(drive({u"Q/"_s, u"Q/e/"_s, u"Q/d/"_s, u"Q/d/f"_s})));
        QCOMPARE(text(in_parent), u"Q(e() d(f))"_s);
        QVERIFY(!in_parent.differs_from_drive());

        Arrangement list(drive({u"Album/"_s, u"Album/1"_s, u"Copy/"_s}));
        const int empty = find(list, u"Copy"_s);
        list.apply(list.delete_entries({find(list, u"Album"_s)}));
        list.apply(list.rename(empty, u"Album"_s));
        list.apply(list.add(Incoming{{folder(u"Copy"_s), file(u"f"_s, 0)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        const Arrangement done = list.rebased(copied(drive({u"Album/"_s, u"Copy/"_s, u"Copy/f"_s})));
        QCOMPARE(text(done), u"Album() Copy(f)"_s);
        QVERIFY(!done.differs_from_drive());
    }

    // A file moved out of the twin already, in a folder that has its new name: the deleted one is still there.
    void a_deleted_folder_is_known_in_a_renamed_one() {
        Arrangement list(drive({u"P/"_s, u"P/Album/"_s, u"P/Album/1"_s, u"P/Album/2"_s, u"P/Copy/"_s, u"P/Copy/1=P/Album/1"_s,
                                u"P/Copy/2=P/Album/2"_s}));
        const int copy = find(list, u"Copy"_s);
        list.apply(list.move({list.children(copy).back()}, top_entry, -1).change);
        list.apply(list.delete_entries({find(list, u"Album"_s)}));
        list.apply(list.rename(copy, u"Album"_s));
        list.apply(list.rename(find(list, u"P"_s), u"Q"_s));
        const Arrangement kept = list.rebased(drive({u"Q/"_s, u"Q/Album/"_s, u"Q/Album/1=P/Album/1"_s, u"Q/Album/2=P/Album/2"_s,
                                                     u"Q/Copy/"_s, u"Q/Copy/1=P/Album/1"_s, u"2=P/Album/2"_s}));
        QCOMPARE(text(kept), text(list));
        QCOMPARE(kept.deletions(), std::vector<int>{find(kept, u"Album"_s)});
        QVERIFY(check_plan(kept));
    }

    // The renamed folder got a new file equal to one the deleted folder held, copied by now, and one that is not.
    void a_new_file_equal_to_a_deleted_one_tells_no_deleted_folder() {
        Arrangement list(drive({u"Album/"_s, u"Album/1"_s, u"Album/2"_s, u"Album/3"_s, u"Copy/"_s, u"Copy/1=Album/1"_s,
                                u"Copy/2=Album/2"_s}));
        const int copy = find(list, u"Copy"_s);
        IncomingEntry equal = file(u"3"_s);
        equal.size = size_of(u"Album/3"_s);
        equal.modified = list.modified(list.children(1).back());
        list.apply(list.delete_entries({find(list, u"Album"_s)}));
        list.apply(list.rename(copy, u"Album"_s));
        list.apply(list.add(Incoming{{equal, file(u"4"_s)}, {}}, copy, -1, DuplicatePolicy::leave_out));
        const Arrangement kept = list.rebased(drive({u"Album/"_s, u"Album/1"_s, u"Album/2"_s, u"Album/3"_s}));
        QCOMPARE(text(kept), u"Album(1 2 3 4)"_s);
        QVERIFY(!kept.has_deletions());
        QCOMPARE(files_to_copy(kept), 1);
    }

    // Nothing is done yet: the deleted twin is known also in a deleted folder that a new one is to replace.
    void a_deleted_folder_is_known_in_a_deleted_one() {
        const DriveContents before = drive({u"N/"_s, u"N/Album/"_s, u"N/Album/1"_s, u"N/Album/2"_s, u"Copy/"_s,
                                            u"Copy/1=N/Album/1"_s, u"Copy/2=N/Album/2"_s});
        Arrangement list(before);
        const int copy = find(list, u"Copy"_s);
        list.apply(list.delete_entries({find(list, u"N"_s)}));
        list.apply(list.add(Incoming{{folder(u"N"_s)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        const int replacing = list.children(top_entry).back();
        list.apply(list.move({copy}, replacing, 0).change);
        list.apply(list.rename(copy, u"Album"_s));
        list.apply(list.add(Incoming{{folder(u"Copy"_s)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        const Arrangement kept = list.rebased(before);
        QCOMPARE(text(kept), text(list));
        QCOMPARE(kept.deletions(), std::vector<int>{1});
        QVERIFY(check_plan(kept));
    }

    // Another program removed a folder that was to take the next one's name: the others are where they were.
    void a_folder_gone_does_not_move_the_others_on() {
        Arrangement list(drive({u"C/"_s, u"C/c"_s, u"B/"_s, u"B/b"_s, u"A/"_s, u"A/a"_s}));
        const int first = find(list, u"A"_s);
        const int second = find(list, u"B"_s);
        list.apply(list.delete_entries({find(list, u"C"_s)}));
        list.apply(list.rename(second, u"C"_s));
        list.apply(list.rename(first, u"B"_s));
        const Arrangement kept = list.rebased(drive({u"C/"_s, u"C/c"_s, u"B/"_s, u"B/b"_s}));
        QCOMPARE(text(kept), u"C(c) C(b)"_s);
        QCOMPARE(kept.deletions(), std::vector<int>{1});
        // The one that was to take the deleted one's name is gone.
        const Arrangement alone = list.rebased(drive({u"C/"_s, u"C/c"_s, u"A/"_s, u"A/a"_s}));
        QCOMPARE(text(alone), u"C(c) B(a)"_s);
        QCOMPARE(alone.deletions(), std::vector<int>{1});
    }

    // Three equal files: the first deleted, each of the others under the name of the one before it by now.
    void a_twin_that_moved_up_behind_another_is_not_deleted() {
        Arrangement list(drive({u"1"_s, u"2=1"_s, u"3=1"_s, u"z"_s}));
        const int second = find(list, u"2"_s);
        const int third = find(list, u"3"_s);
        list.apply(list.delete_entries({find(list, u"1"_s)}));
        list.apply(list.rename(second, u"1"_s));
        list.apply(list.rename(third, u"2"_s));
        const Arrangement done = list.rebased(drive({u"1"_s, u"2=1"_s, u"z"_s}));
        QCOMPARE(text(done), u"1 2 z"_s);
        QVERIFY(!done.differs_from_drive());
    }

    // Another program removed the file that was to stay: its equal, marked for deletion, is the last one now.
    void the_last_copy_of_a_file_that_stays_is_not_deleted() {
        Arrangement list(drive({u"a"_s, u"b=a"_s, u"z"_s}));
        list.apply(list.delete_entries({find(list, u"a"_s)}));
        const Arrangement kept = list.rebased(drive({u"a"_s, u"z"_s}));
        QCOMPARE(text(kept), u"b z"_s);
        QVERIFY(!kept.has_deletions());
        // Renamed to the deleted one's name already, and another program put a file where it was.
        Arrangement renamed(drive({u"a"_s, u"b=a"_s, u"z"_s}));
        const int copy = find(renamed, u"b"_s);
        renamed.apply(renamed.delete_entries({find(renamed, u"a"_s)}));
        renamed.apply(renamed.rename(copy, u"a"_s));
        const Arrangement done = renamed.rebased(drive({u"a"_s, u"b=other"_s, u"z"_s}));
        QCOMPARE(text(done), u"a z b"_s);
        QVERIFY(!done.has_deletions());
        // With both marked, it goes.
        list.apply(list.delete_entries({find(list, u"b"_s)}));
        QVERIFY(list.rebased(drive({u"a"_s, u"z"_s})).has_deletions());
    }

    // Another program removed the file that was to stay, and one of its size but another time is marked: that is another
    // file, and it goes.
    void a_file_of_the_size_of_one_that_is_gone_is_still_deleted() {
        DriveContents before = drive({u"a"_s, u"b"_s});
        before.entries.at(2).size = before.entries.at(1).size;
        Arrangement list(before);
        list.apply(list.delete_entries({find(list, u"a"_s)}));
        const Arrangement kept = list.rebased(drive({u"a"_s}));
        QCOMPARE(text(kept), u"a"_s);
        QCOMPARE(kept.deletions(), std::vector<int>{1});
    }

    // Another program removed the folder that was to get the name of the one that keeps its file, and that one is taken for
    // it: of the equal files that are to go, the one that lies where it was seen is the one that stays.
    void of_equal_files_the_one_where_it_was_seen_is_kept() {
        Arrangement list(drive({u"0"_s, u"x/"_s, u"x/1=0"_s, u"y/"_s, u"y/1=0"_s}));
        list.apply(list.delete_entries({find(list, u"0"_s), at(list, u"x/1"_s)}));
        list.apply(list.rename(at(list, u"y"_s), u"9"_s));
        list.apply(list.rename(at(list, u"x"_s), u"y"_s));
        const Arrangement kept = list.rebased(drive({u"0"_s, u"y/"_s, u"y/1=0"_s}));
        QCOMPARE(kept.deletions(), std::vector<int>{find(kept, u"0"_s)});
        QCOMPARE(text(kept), u"0 y(1)"_s);
    }

    // An empty folder is known by nothing but its name. A new folder in it that is not there yet says nothing of the
    // deleted folder that still has the name it is to get, also when that one holds a folder called the same.
    void a_deleted_folder_is_not_taken_for_an_empty_one_that_gets_its_name() {
        Arrangement list(drive({u"Old/"_s, u"Old/1.mp3"_s, u"Old/CD1/"_s, u"Old/CD1/2.mp3"_s, u"New/"_s, u"z"_s}));
        const int album = find(list, u"New"_s);
        list.apply(list.delete_entries({find(list, u"Old"_s)}));
        list.apply(list.rename(album, u"Old"_s));
        list.apply(list.add(Incoming{{folder(u"CD1"_s), file(u"4.mp3"_s, 0)}, {}}, album, 0, DuplicatePolicy::leave_out));
        const Arrangement kept = list.rebased(list.seen());
        QCOMPARE(text(kept), text(list));
        QCOMPARE(kept.deletions(), list.deletions());
        QCOMPARE(kept.entry(album).name, "Old");
        int stops = 0;
        QVERIFY(comes_through_every_stop(list, stops, text(list)));
    }

    // A folder was renamed, and a new one of its old name took a song of it, which stands at its old path again.
    void a_renamed_folder_is_known_beside_the_new_one_that_took_its_song() {
        Arrangement list(drive({u"x/"_s, u"x/1"_s, u"x/s/"_s, u"z"_s}));
        list.apply(list.rename(at(list, u"x"_s), u"Album"_s));
        list.apply(list.add(Incoming{{folder(u"x"_s), file(u"2"_s, 0)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        list.apply(list.move({at(list, u"Album/1"_s)}, at(list, u"x"_s), 0).change);
        QCOMPARE(text(list), u"x(1 2) Album(s()) z"_s);
        int stops = 0;
        QVERIFY(comes_through_every_stop(list, stops, text(list)));
    }

    // Folders that were moved into each other and then deleted go, wherever the deepest of them was.
    void folders_deleted_inside_each_other_keep_their_marks() {
        Arrangement list(drive({u"x/"_s, u"x/1"_s, u"x/s/"_s, u"y/"_s, u"y/2"_s, u"y/s/"_s}));
        const int inner = at(list, u"x/s"_s);
        const int outer = at(list, u"y/s"_s);
        list.apply(list.move({inner}, outer, 0).change);
        list.apply(list.move({at(list, u"x"_s)}, inner, 0).change);
        list.apply(list.delete_entries({outer}));
        QCOMPARE(text(list), u"y(2 s(s(x(1))))"_s);
        bool carried_over = false;
        const Arrangement kept =
            list.rebased(drive({u"x/"_s, u"x/1"_s, u"x/s/"_s, u"y/"_s, u"y/2"_s}), &carried_over);
        QVERIFY(carried_over);
        QCOMPARE(kept.deletions(), std::vector<int>{find(kept, u"x"_s)});
        QCOMPARE(text(kept), u"x(1 s()) y(2)"_s);
        QVERIFY(check_plan(kept));
        int stops = 0;
        QVERIFY(comes_through_every_stop(list, stops, text(list)));
    }

    // Random lists over a drive of twins, their writes stopped after each step: what goes on from there ends with the
    // files the whole write would have left.
    void random_twins_come_through_a_stopped_write() {
        constexpr int lists = 300;
        std::mt19937 random(seed); // NOLINT(bugprone-random-generator-seed): the same lists each run
        int stops = 0;
        for (int round = 0; round < lists; ++round) {
            const Arrangement list = twin_wishes(random);
            QVERIFY(comes_through_every_stop(list, stops, u"list %1"_s.arg(round)));
        }
        QVERIFY(stops > lists);
    }

    // The same with conversions, in folders that are renamed, moved and swapped, over songs that are there in two formats:
    // no song is taken for the converted copy of another.
    void random_conversions_come_through_a_stopped_write() {
        constexpr int lists = 500;
        std::mt19937 random(seed); // NOLINT(bugprone-random-generator-seed): the same lists each run
        int stops = 0;
        for (int round = 0; round < lists; ++round) {
            QVERIFY(comes_through_every_stop(song_wishes(random), stops, u"list %1"_s.arg(round)));
        }
        QVERIFY(stops > lists);
    }

    void a_folder_with_another_drive_in_it_is_not_deleted() {
        constexpr std::size_t mounted = 3;
        DriveContents contents = drive({u"a"_s, u"p/"_s, u"p/m/"_s, u".Trash-1/"_s, u".Trash-1/n/"_s});
        contents.entries[mounted].other_drive = true;
        DriveContents in_trash = contents;
        in_trash.entries[mounted].other_drive = false;
        in_trash.entries.back().other_drive = true;
        Arrangement list(contents);
        QVERIFY(list.delete_entries({find(list, u"m"_s)}).empty());
        QVERIFY(list.delete_entries({find(list, u"p"_s)}).empty());
        list.apply(list.delete_entries({find(list, u"p"_s), find(list, u"a"_s)}));
        QCOMPARE(list.deletions(), std::vector<int>{find(list, u"a"_s)});
        const Arrangement trash(in_trash);
        QVERIFY(trash.empty_trash().empty());
        QVERIFY(!trash.has_trash_to_empty());
        // What is in the trash beside it goes, also when chosen with the trash.
        DriveContents in_trash_folder = drive({u".Trash-1/"_s, u".Trash-1/d/"_s, u".Trash-1/d/f"_s, u".Trash-1/d/m/"_s});
        in_trash_folder.entries.back().other_drive = true;
        Arrangement emptied(in_trash_folder);
        const int trash_folder = find_hidden(emptied, u".Trash-1"_s);
        emptied.apply(emptied.delete_entries({trash_folder, find_hidden(emptied, u"f"_s)}));
        QCOMPARE(emptied.deletions(), std::vector<int>{find_hidden(emptied, u"f"_s)});
        // A file with another drive on it stays too.
        DriveContents bound = drive({u"a"_s, u"b"_s});
        bound.entries.back().other_drive = true;
        const Arrangement kept_file(bound);
        QVERIFY(kept_file.delete_entries({find(kept_file, u"b"_s)}).empty());
        // Chosen with the folder that stays, a file in it goes.
        DriveContents beside = drive({u"p/"_s, u"p/f"_s, u"p/m/"_s});
        beside.entries.back().other_drive = true;
        Arrangement chosen(beside);
        chosen.apply(chosen.delete_entries({find(chosen, u"p"_s), find(chosen, u"f"_s)}));
        QCOMPARE(chosen.deletions(), std::vector<int>{find(chosen, u"f"_s)});
        // A new file dropped there leaves the list.
        chosen.apply(chosen.add(Incoming{{file(u"new"_s)}, {}}, find(chosen, u"p"_s), 0, DuplicatePolicy::leave_out));
        chosen.apply(chosen.delete_entries({find(chosen, u"p"_s), find(chosen, u"new"_s)}));
        QCOMPARE(text(chosen), u"p(f m())"_s);
        // Marked before the other drive was mounted there.
        Arrangement before(drive({u"a"_s, u"p/"_s, u"p/m/"_s}));
        before.apply(before.delete_entries({find(before, u"p"_s)}));
        DriveContents fresh = drive({u"a"_s, u"p/"_s, u"p/m/"_s});
        fresh.entries[mounted].other_drive = true;
        const Arrangement kept = before.rebased(fresh);
        QVERIFY(!kept.has_deletions());
        QVERIFY(check_plan(kept));
    }

    // Nothing comes into the folder another drive is mounted on: a copy there would cross drives and fail halfway.
    void nothing_comes_into_a_folder_that_another_drive_is_on() {
        DriveContents contents = drive({u"a"_s, u"p/"_s, u"p/m/"_s});
        // "p/m/", the folder another drive is mounted on.
        constexpr std::size_t mounted = 3;
        contents.entries[mounted].other_drive = true;
        Arrangement list(contents);
        const int m = find(list, u"m"_s);
        QVERIFY(list.is_other_drive(m));
        QVERIFY(!list.is_other_drive(find(list, u"p"_s)));
        QVERIFY(!list.is_other_drive(find(list, u"a"_s)));
        QVERIFY(list.add(Incoming{{file(u"new"_s)}, {}}, m, 0, DuplicatePolicy::leave_out).empty());
        const Arrangement::Move move = list.move({find(list, u"a"_s)}, m, 0);
        QVERIFY(move.change.empty());
        QVERIFY(move.name_taken.empty());
        QVERIFY(move.boot_files.empty());
        QCOMPARE(text(list), u"a p(m())"_s);
        // Into the folder above it still goes.
        list.apply(list.add(Incoming{{file(u"new"_s)}, {}}, find(list, u"p"_s), 0, DuplicatePolicy::leave_out));
        QCOMPARE(text(list), u"a p(new m())"_s);
    }

    // A dropped folder does not merge into a same-named folder another drive is mounted on: the write would refuse it
    // later, so it comes under a free name, and counts as no duplicate.
    void a_dropped_folder_does_not_merge_into_a_mounted_one() {
        DriveContents contents = drive({u"a"_s, u"p/"_s, u"p/m"_s});
        contents.entries[2].other_drive = true;
        Arrangement list(contents);
        QVERIFY(list.is_other_drive(find(list, u"p"_s)));
        const Incoming incoming{{folder(u"p"_s), file(u"n"_s, 0)}, {}};
        QCOMPARE(list.count_duplicates(incoming, top_entry), 0);
        list.apply(list.add(incoming, top_entry, -1, DuplicatePolicy::leave_out));
        QCOMPARE(text(list), u"a p(m) p (2)(n)"_s);
        QVERIFY(check_plan(list));
        // Under "Add them as well" too.
        Arrangement both(contents);
        both.apply(both.add(incoming, top_entry, -1, DuplicatePolicy::keep_both));
        QCOMPARE(text(both), u"a p(m) p (2)(n)"_s);
        QVERIFY(check_plan(both));
    }

    void a_folder_with_a_new_entry_is_no_longer_deleted() {
        Arrangement list(drive({u"c"_s, u"d/"_s, u"d/x"_s}));
        list.apply(list.delete_entries({find(list, u"d"_s)}));
        // Another program put a file into it.
        const Arrangement kept = list.rebased(drive({u"c"_s, u"d/"_s, u"d/x"_s, u"d/new"_s}));
        QVERIFY(!kept.is_deleted(find(kept, u"d"_s)));
        QVERIFY(!kept.is_deleted(find(kept, u"new"_s)));
        QVERIFY(kept.is_deleted(find(kept, u"x"_s)));
        QVERIFY(check_plan(kept));
    }

    void a_file_changed_meanwhile_is_not_deleted() {
        Arrangement list(drive({u"a"_s, u"b"_s}));
        list.apply(list.delete_entries({find(list, u"a"_s)}));
        DriveContents other = drive({u"a"_s, u"b"_s});
        other.entries[1].size += 1;
        QVERIFY(!list.rebased(other).is_deleted(find(list.rebased(other), u"a"_s)));
        DriveContents later = drive({u"a"_s, u"b"_s});
        later.entries[1].modified += time_later;
        QVERIFY(!list.rebased(later).has_deletions());
        QVERIFY(list.rebased(drive({u"a"_s, u"b"_s})).has_deletions());
    }

    void a_wished_name_that_is_taken_meanwhile_is_left_off() {
        Arrangement list(drive({u"a"_s, u"b"_s}));
        list.apply(list.rename(find(list, u"a"_s), u"z"_s));
        const Arrangement kept = list.rebased(drive({u"a"_s, u"b"_s, u"Z"_s}));
        QCOMPARE(text(kept), u"a b Z"_s);
        QVERIFY(check_plan(kept));
        // A swap of two names, written halfway.
        Arrangement swap(drive({u"a"_s, u"b"_s, u"t"_s}));
        swap.apply(swap.rename(find(swap, u"a"_s), u"t2"_s));
        swap.apply(swap.rename(find(swap, u"b"_s), u"a"_s));
        swap.apply(swap.rename(find(swap, u"t2"_s), u"b"_s));
        QCOMPARE(text(swap), u"b a t"_s);
        QVERIFY(check_plan(swap));
        // The same swap, halfway written to the drive: the first rename done, the other two not.
        const Arrangement halfway = swap.rebased(drive({u"t2=a"_s, u"b"_s, u"t"_s}));
        QCOMPARE(text(halfway), u"a t t2"_s);
        QVERIFY(halfway.differs_from_drive());
        QVERIFY(check_plan(halfway));
    }

    void audio_files_and_where_to_read_them() {
        Arrangement list(drive({u"a.mp3"_s, u"b.txt"_s, u"c/"_s, u"c/d.wav"_s}));
        QVERIFY(list.has_audio());
        QCOMPARE(list.readable_path(find(list, u"c"_s), std::filesystem::path(u"/stick"_s.toStdString())), std::filesystem::path(u"/stick/c"_s.toStdString()));
        QCOMPARE(list.readable_path(find(list, u"d.wav"_s), std::filesystem::path(u"/stick"_s.toStdString())), std::filesystem::path(u"/stick/c/d.wav"_s.toStdString()));
        // A renamed file is read where it lies on the drive, not under its new name.
        list.apply(list.rename(find(list, u"d.wav"_s), u"e.mp3"_s));
        QCOMPARE(list.readable_path(find(list, u"e.mp3"_s), std::filesystem::path(u"/stick"_s.toStdString())), std::filesystem::path(u"/stick/c/d.wav"_s.toStdString()));
        // A new file is read where it came from.
        Arrangement adding(drive({u"a.mp3"_s}));
        adding.apply(adding.add(Incoming{{file(u"new.flac"_s)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        QCOMPARE(adding.readable_path(find(adding, u"new.flac"_s), std::filesystem::path(u"/stick"_s.toStdString())), std::filesystem::path(u"/from/new.flac"_s.toStdString()));
        // Only text files: no audio. What a trash folder holds is not shown, so its audio does not count either.
        QVERIFY(!Arrangement(drive({u"a.txt"_s, u"b"_s})).has_audio());
        QVERIFY(!Arrangement(drive({u".Trash-1000/"_s, u".Trash-1000/a.mp3"_s})).has_audio());
    }

    void knows_the_trash_and_marks_of_devices() {
        const Arrangement list(drive({u"dcim/"_s, u".Trash-1000/"_s, u".Trash-1000/a"_s, u".Trash-1000/b"_s, u"x/"_s,
                                      u"x/.Trash-1/"_s}));
        QVERIFY(list.was_top_folder(u"DCIM"_s));
        QVERIFY(!list.was_top_folder(u"Android"_s));
        const int trash = find(list, u".Trash-1000"_s);
        QVERIFY(list.is_trash(trash));
        QCOMPARE(list.bytes_in(trash), size_of(u".Trash-1000/a"_s) + size_of(u".Trash-1000/b"_s));
        QVERIFY(!list.is_trash(find(list, u".Trash-1"_s)));
        QCOMPARE(find(list, u"a"_s), no_entry);
    }

    // ---- Conversions ----

    void converts_the_songs_and_leaves_out_the_rest() {
        Arrangement list(drive({u"a.flac"_s, u"b.mp3"_s, u"c.txt"_s, u"d/"_s, u"d/e.flac"_s, u"d/f.wav"_s}));
        QVERIFY(list.has_songs({find(list, u"d"_s)}));
        QVERIFY(!list.has_songs({find(list, u"c.txt"_s)}));
        const Arrangement::Converted converted = list.convert(
            {find(list, u"a.flac"_s), find(list, u"b.mp3"_s), find(list, u"c.txt"_s), find(list, u"d"_s)}, AudioFormat::mp3);
        QCOMPARE(converted.same_format, 1);
        QCOMPARE(converted.not_audio, 1);
        QVERIFY(converted.refused.isEmpty());
        QCOMPARE(converted.change.entries.size(), 3U);
        list.apply(converted.change);
        QCOMPARE(text(list), u"a.mp3 b.mp3 c.txt d(e.mp3 f.mp3)"_s);
        QCOMPARE(marks(list), (QStringList{u"a.mp3:Converted"_s, u"d:Changed inside"_s, u"e.mp3:Converted"_s,
                                           u"f.mp3:Converted"_s}));
        QCOMPARE(list.conversion(find(list, u"a.mp3"_s)), AudioFormat::mp3);
        QCOMPARE(list.source_format(find(list, u"a.mp3"_s)), AudioFormat::flac);
        QCOMPARE(list.conversions(), (std::map<AudioFormat, int>{{AudioFormat::mp3, 3}}));
        QCOMPARE(list.replaced_by_conversions().size(), 3U);
        QVERIFY(list.differs_from_drive());
        // One step back.
        list.take_back(converted.change);
        QCOMPARE(text(list), u"a.flac b.mp3 c.txt d(e.flac f.wav)"_s);
        QVERIFY(marks(list).isEmpty());
        QVERIFY(!list.differs_from_drive());
        QVERIFY(!list.conversion(find(list, u"a.flac"_s)));
    }

    void a_name_the_folder_holds_already_is_refused() {
        Arrangement list(drive({u"a.flac"_s, u"a.mp3"_s, u"x.flac"_s, u"x.wav"_s}));
        const Arrangement::Converted converted = list.convert(
            {find(list, u"a.flac"_s), find(list, u"x.flac"_s), find(list, u"x.wav"_s)}, AudioFormat::mp3);
        // a.mp3 is there; the two x songs cannot both become x.mp3.
        QCOMPARE(converted.refused, (QStringList{u"a.flac"_s, u"x.wav"_s}));
        list.apply(converted.change);
        QCOMPARE(text(list), u"a.flac a.mp3 x.mp3 x.wav"_s);
    }

    void converted_to_its_own_format_a_song_is_no_longer_converted() {
        Arrangement list(drive({u"a.flac"_s}));
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::mp3).change);
        list.apply(list.convert({find(list, u"a.mp3"_s)}, AudioFormat::wav).change);
        QCOMPARE(text(list), u"a.wav"_s);
        QCOMPARE(list.conversion(find(list, u"a.wav"_s)), AudioFormat::wav);
        list.apply(list.convert({find(list, u"a.wav"_s)}, AudioFormat::flac).change);
        QCOMPARE(text(list), u"a.flac"_s);
        QVERIFY(!list.differs_from_drive());
        // A rename or a deletion keeps the conversion, and undoing it brings it back.
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::ogg_vorbis).change);
        const Arrangement::Change renaming = list.rename(find(list, u"a.ogg"_s), u"b.ogg"_s);
        list.apply(renaming);
        QCOMPARE(list.conversion(find(list, u"b.ogg"_s)), AudioFormat::ogg_vorbis);
        const Arrangement::Change deletion = list.delete_entries({find(list, u"b.ogg"_s)});
        list.apply(deletion);
        QVERIFY(list.conversions().empty());
        list.take_back(deletion);
        QCOMPARE(list.conversion(find(list, u"b.ogg"_s)), AudioFormat::ogg_vorbis);
    }

    void the_plan_replaces_a_song_of_the_drive_in_its_place() {
        Arrangement list(drive({u"x"_s, u"a.flac"_s, u"z"_s}));
        const int song = find(list, u"a.flac"_s);
        list.apply(list.convert({song}, AudioFormat::mp3).change);
        constexpr int lower_kilobits = 128;
        ConversionSettings settings;
        settings.of(AudioFormat::mp3).kilobits = lower_kilobits;
        const DrivePlan plan = list.write_plan(settings);
        QCOMPARE(plan.size(), list.plan().size() + 1);
        const PlannedEntry& converted = plan.back();
        QCOMPARE(converted.name, "a.mp3"s);
        QCOMPARE(converted.replaces, song);
        QCOMPARE(converted.on_drive, no_entry);
        QCOMPARE(converted.conversion->settings.kilobits, lower_kilobits);
        QCOMPARE(plan[top_entry].children, (std::vector<int>{1, static_cast<int>(plan.size()) - 1, 3}));
        const PlannedEntry& original = plan.at(static_cast<std::size_t>(song));
        QVERIFY(original.deleted);
        QCOMPARE(original.name, "a.flac"s);
        QVERIFY(!original.conversion);
    }

    void a_new_song_is_converted_on_its_way() {
        Arrangement list(drive({u"a.mp3"_s}));
        list.apply(list.add(Incoming{{file(u"new.flac"_s)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        list.apply(list.convert({find(list, u"new.flac"_s)}, AudioFormat::mp3).change);
        const int song = find(list, u"new.mp3"_s);
        QCOMPARE(list.mark(song), Mark::added);
        QCOMPARE(list.entry(song).source, std::filesystem::path("/from/new.flac"));
        const DrivePlan plan = list.write_plan();
        QCOMPARE(plan.size(), list.plan().size());
        QCOMPARE(plan.at(static_cast<std::size_t>(song)).conversion->target, AudioFormat::mp3);
        QVERIFY(list.replaced_by_conversions().empty());
    }

    void lossy_to_lossy_is_told() {
        Arrangement list(drive({u"s.opus"_s, u"t.m4a"_s}));
        list.set_tags(find(list, u"t.m4a"_s), AudioTags{.format = AudioFormat::aac});
        list.apply(list.convert({find(list, u"s.opus"_s), find(list, u"t.m4a"_s)}, AudioFormat::mp3).change);
        QVERIFY(list.loses_more(find(list, u"s.mp3"_s)));
        QVERIFY(list.loses_more(find(list, u"t.mp3"_s)));
        QVERIFY(list.has_lossy_conversions());
        list.apply(list.convert({find(list, u"s.mp3"_s)}, AudioFormat::flac).change);
        QVERIFY(!list.loses_more(find(list, u"s.flac"_s)));
        // An ALAC song in an .m4a is no AAC one: converted to AAC, it keeps its name.
        Arrangement apple(drive({u"l.m4a"_s}));
        apple.set_tags(find(apple, u"l.m4a"_s), AudioTags{.format = AudioFormat::alac});
        apple.apply(apple.convert({find(apple, u"l.m4a"_s)}, AudioFormat::aac).change);
        QCOMPARE(apple.conversion(find(apple, u"l.m4a"_s)), AudioFormat::aac);
        QVERIFY(apple.differs_from_drive());
        QVERIFY(!apple.loses_more(find(apple, u"l.m4a"_s)));
    }

    // Marked before its contents were read, for the format they then show: the mark counts as none, whatever undo and redo do
    // with it, and the file is written as it is.
    void a_song_is_not_converted_to_the_format_it_turns_out_to_have() {
        const AudioTags aac{.format = AudioFormat::aac, .length = song_length, .in_mp4 = true};
        Arrangement list(drive({u"a.m4a"_s, u"b.m4b"_s, u"z"_s}));
        const int song = find(list, u"a.m4a"_s);
        const int book = find(list, u"b.m4b"_s);
        const Arrangement::Change marking = list.convert({song}, AudioFormat::aac).change;
        list.apply(marking);
        QCOMPARE(list.conversion(song), AudioFormat::aac);
        QCOMPARE(list.mark(song), Mark::converted);
        list.set_tags(song, aac);
        list.update_marks();
        const auto is_as_it_was = [&list, song] {
            const DrivePlan plan = list.write_plan();
            const bool converts = plan.size() != list.plan().size() || plan.at(static_cast<std::size_t>(song)).conversion ||
                                  plan.at(static_cast<std::size_t>(song)).deleted;
            return !converts && !list.conversion(song) && marks(list).isEmpty() && !list.differs_from_drive() && list.conversions().empty() &&
                   list.replaced_by_conversions().empty() && !list.has_lossy_conversions() &&
                   list.listed_size(song) == size_of(u"a.m4a"_s) && !bytes_of(list).has_new_files;
        };
        QVERIFY(is_as_it_was());
        QCOMPARE(list.converted_already(), (std::map<AudioFormat, int>{{AudioFormat::aac, 1}}));
        QCOMPARE(list.convert({song}, AudioFormat::aac).same_format, 1);
        list.take_back(marking);
        QVERIFY(is_as_it_was());
        list.apply(marking);
        QVERIFY(is_as_it_was());

        // Another format, or a name, is a wish like any other.
        const Arrangement::Change other = list.convert({song}, AudioFormat::mp3).change;
        list.apply(other);
        QCOMPARE(list.conversions(), (std::map<AudioFormat, int>{{AudioFormat::mp3, 1}}));
        list.take_back(other);
        QVERIFY(is_as_it_was());
        list.apply(list.rename(song, u"c.m4a"_s));
        QCOMPARE(marks(list), QStringList{u"c.m4a:Renamed"_s});
        QCOMPARE(list.write_plan().size(), list.plan().size());

        // A drive read again whose titles are not read yet knows it still.
        list.apply(list.convert({book}, AudioFormat::aac).change);
        list.set_tags(book, aac);
        const Arrangement kept = list.rebased(drive({u"c.m4a=a.m4a"_s, u"b.m4a=b.m4b"_s, u"z"_s}));
        QCOMPARE(text(kept), u"c.m4a b.m4a z"_s);
        QVERIFY(kept.conversions().empty());
        QVERIFY(!kept.differs_from_drive());

        // Nor is it taken for its own copy where a write that was stopped had found that out by itself.
        Arrangement unread(drive({u"b.m4b"_s, u"z"_s}));
        unread.apply(unread.convert({find(unread, u"b.m4b"_s)}, AudioFormat::aac).change);
        const Arrangement stopped = unread.rebased(drive({u"b.m4a=b.m4b"_s, u"z"_s}));
        QVERIFY(!stopped.has_deletions());
        QCOMPARE(stopped.conversion(find(stopped, u"b.m4a"_s)), AudioFormat::aac);

        // One of the computer is copied as it is. FLAC in an Ogg file still becomes a FLAC file, as its name says by then.
        Arrangement added(drive({u"z"_s}));
        added.apply(added.add(Incoming{{file(u"n.m4a"_s), file(u"o.oga"_s)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const int new_song = find(added, u"n.m4a"_s);
        const int ogg = find(added, u"o.oga"_s);
        added.apply(added.convert({new_song}, AudioFormat::aac).change);
        added.apply(added.convert({ogg}, AudioFormat::flac).change);
        added.set_tags(new_song, aac);
        added.set_tags(ogg, AudioTags{.format = AudioFormat::flac, .in_ogg = true});
        QCOMPARE(added.conversions(), (std::map<AudioFormat, int>{{AudioFormat::flac, 1}}));
        QVERIFY(!added.write_plan().at(static_cast<std::size_t>(new_song)).conversion);
        QCOMPARE(bytes_of(added).new_files, size_of_new + added.listed_size(ogg));
    }

    // A bare AAC stream is another kind of file than the .m4a, and FLAC in an Ogg file than the .flac: each is converted,
    // whether it was marked before its contents were read or after.
    void a_song_in_another_kind_of_file_is_converted_to_its_own_format() {
        struct Case {
            QString name;
            QString converted;
            AudioFormat format;
            AudioTags tags;
        };
        const std::array<Case, 2> cases{
            {{u"a.aac"_s, u"a.m4a"_s, AudioFormat::aac, AudioTags{.format = AudioFormat::aac, .length = song_length}},
             {u"o.oga"_s, u"o.flac"_s, AudioFormat::flac,
              AudioTags{.format = AudioFormat::flac, .length = song_length, .in_ogg = true}}}};
        for (const Case& one : cases) {
            Arrangement list(drive({one.name}));
            const int song = find(list, one.name);
            QCOMPARE(list.convert({song}, one.format).same_format, 0);
            list.set_tags(song, one.tags);
            const Arrangement::Converted converted = list.convert({song}, one.format);
            QCOMPARE(converted.same_format, 0);
            list.apply(converted.change);
            QCOMPARE(text(list), one.converted);
            QCOMPARE(list.conversion(song), one.format);
            QCOMPARE(list.convert({song}, one.format).same_format, 1);
            // Its own format takes back a mark for another one, as it does for every song.
            list.apply(list.convert({song}, AudioFormat::mp3).change);
            list.apply(list.convert({song}, one.format).change);
            QCOMPARE(text(list), one.name);
            QVERIFY(!list.differs_from_drive());
        }
        // What the contents do not tell, the ending does.
        Arrangement unknown(drive({u"w.wav"_s}));
        unknown.set_tags(find(unknown, u"w.wav"_s), AudioTags{});
        QCOMPARE(unknown.convert({find(unknown, u"w.wav"_s)}, AudioFormat::wav).same_format, 1);
    }

    // Until the contents are read the ending tells the format, as far as it can.
    void an_ending_tells_the_format_of_a_song_that_is_not_read_yet() {
        const Arrangement list(drive({u"a.aif"_s, u"b.AIFF"_s, u"c.m4a"_s, u"d.m4b"_s, u"e.oga"_s, u"f.mp3"_s, u"g.mp3.txt"_s}));
        const auto format = [&list](const QString& name) { return list.source_format(find(list, name)); };
        QCOMPARE(format(u"a.aif"_s), AudioFormat::aiff);
        QCOMPARE(format(u"b.AIFF"_s), AudioFormat::aiff);
        QCOMPARE(format(u"f.mp3"_s), AudioFormat::mp3);
        for (const QString& name : {u"c.m4a"_s, u"d.m4b"_s, u"e.oga"_s, u"g.mp3.txt"_s}) {
            QCOMPARE(format(name), AudioFormat::unknown);
        }
    }

    // What follows a dot far from the end is no ending, for the details window and for what Rename chooses either.
    void a_long_rest_behind_a_dot_is_no_ending() {
        const QString name = u"Live. A long title without an ending"_s;
        const DriveContents contents = drive({name, u"a.MP3"_s, u".hidden"_s});
        QStringList endings;
        std::ranges::transform(report_on(contents).types, std::back_inserter(endings), &FileType::ending);
        endings.sort();
        QCOMPARE(endings, (QStringList{QString(), u"mp3"_s}));

        DriveModel model;
        model.set_arrangement(Arrangement(contents));
        DriveView view(model);
        view.show();
        const auto chosen_to_rename = [&view](int entry) {
            view.rename(entry);
            const auto* editor = view.findChild<QLineEdit*>();
            // The choice is made once the editor is open.
            QCoreApplication::processEvents();
            const QString chosen = editor == nullptr ? QString() : editor->selectedText();
            static_cast<void>(view.finish_editing());
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            return chosen;
        };
        QCOMPARE(chosen_to_rename(find(model.arrangement(), name)), name);
        QCOMPARE(chosen_to_rename(find(model.arrangement(), u"a.MP3"_s)), u"a"_s);
    }

    void a_conversion_carries_over_to_a_song_as_it_was_marked() {
        Arrangement list(drive({u"a.flac"_s, u"b.flac"_s}));
        list.apply(list.convert({find(list, u"a.flac"_s), find(list, u"b.flac"_s)}, AudioFormat::mp3).change);
        DriveContents fresh = drive({u"a.flac"_s, u"b.flac"_s});
        // b.flac is another file now.
        fresh.entries.at(2).size += 1;
        const Arrangement kept = list.rebased(fresh);
        QCOMPARE(text(kept), u"a.mp3 b.flac"_s);
        QCOMPARE(kept.conversion(find(kept, u"a.mp3"_s)), AudioFormat::mp3);
        QVERIFY(!kept.conversion(find(kept, u"b.flac"_s)));
    }

    // The converted copy took the place of a deleted song of its size and time, and its original is gone: the last copy.
    void a_converted_copy_in_a_deleted_songs_place_is_not_deleted() {
        DriveContents before = drive({u"a.mp3"_s, u"a.flac"_s, u"z"_s});
        before.entries.at(1).modified = before.entries.at(2).modified;
        Arrangement list(before);
        list.apply(list.delete_entries({find(list, u"a.mp3"_s)}));
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::mp3).change);
        DriveContents fresh = drive({u"a.mp3"_s, u"z"_s});
        fresh.entries.at(1).modified = before.entries.at(1).modified;
        const Arrangement done = list.rebased(fresh);
        QCOMPARE(text(done), u"a.mp3 z"_s);
        QVERIFY(!done.differs_from_drive());
        // Nothing is done yet: the old song goes, the other is still to be converted.
        const Arrangement kept = list.rebased(before);
        QCOMPARE(kept.deletions(), std::vector<int>{1});
        QCOMPARE(kept.conversions().size(), std::size_t{1});
        // Another program changed the song to convert: it is still the one at its place, and the old song goes.
        DriveContents changed = before;
        changed.entries.at(2).modified += time_later;
        const Arrangement edited = list.rebased(changed);
        QCOMPARE(edited.deletions(), std::vector<int>{1});
        QCOMPARE(text(edited), u"a.mp3 a.flac z"_s);
    }

    // A twin of the original has the original's name by now: it is not the original that goes for the converted copy.
    void a_twin_under_the_name_of_a_converted_original_is_not_deleted() {
        Arrangement list(drive({u"a.flac"_s, u"b.flac=a.flac"_s}));
        const int twin = find(list, u"b.flac"_s);
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::mp3).change);
        list.apply(list.rename(twin, u"a.flac"_s));
        DriveContents fresh = drive({u"a.mp3"_s, u"a.flac"_s});
        fresh.entries.at(1).modified = fresh.entries.at(2).modified;
        const Arrangement done = list.rebased(fresh);
        QCOMPARE(text(done), u"a.mp3 a.flac"_s);
        QVERIFY(!done.differs_from_drive());
    }

    void a_converted_copy_on_the_drive_takes_the_place_and_its_original_goes() {
        Arrangement list(drive({u"a.flac"_s, u"z"_s}));
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::mp3).change);
        // A stop after the copy, before the original went: the copy has the source's time.
        DriveContents fresh = drive({u"a.flac"_s, u"z"_s, u"a.mp3"_s});
        fresh.entries.at(3).modified = fresh.entries.at(1).modified;
        fresh.entries.at(3).size = size_on_drive / 2;
        const Arrangement kept = list.rebased(fresh);
        QCOMPARE(text(kept), u"a.mp3 z a.flac"_s);
        QVERIFY(!kept.conversion(find(kept, u"a.mp3"_s)));
        QVERIFY(kept.is_deleted(find(kept, u"a.flac"_s)));
        QCOMPARE(kept.mark(find(kept, u"a.mp3"_s)), Mark::moved);
    }

    void songs_converted_into_a_new_folder_are_known_there() {
        Arrangement list(drive({u"a.flac"_s, u"b.flac"_s, u"z"_s}));
        const std::vector<int> converted{find(list, u"a.flac"_s), find(list, u"b.flac"_s)};
        list.apply(list.add(Incoming{{folder(u"N"_s), folder(u"M"_s, 0)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        list.apply(list.move(converted, find(list, u"M"_s), 0).change);
        list.apply(list.convert(converted, AudioFormat::mp3).change);
        QCOMPARE(text(list), u"N(M(a.mp3 b.mp3)) z"_s);
        // The first copy is whole.
        Tree half = tree_of(list.seen());
        half.emplace("N", Held());
        half.emplace("N/M", Held());
        half.emplace("N/M/a.mp3", converted_copy(size_of(u"a.flac"_s), list.modified(converted[0])));
        const Arrangement kept = list.rebased(contents_of(half));
        QCOMPARE(kept.deletions(), std::vector<int>{find(kept, u"a.flac"_s)});
        QCOMPARE(kept.conversions(), (std::map<AudioFormat, int>{{AudioFormat::mp3, 1}}));
        QCOMPARE(at(kept, u"N/M/b.mp3"_s), find(kept, u"b.mp3"_s));
        int stops = 0;
        QVERIFY(comes_through_every_stop(list, stops, text(list)));
    }

    // A song that could not be converted was left where its copy was to stand, with its own ending; then the write
    // stopped. It keeps its place there and is still to be converted, so that the next write tells of it.
    void a_song_that_was_not_converted_keeps_its_place() {
        Arrangement list(drive({u"1.flac"_s, u"2.mp3"_s, u"x/"_s}));
        const int song = find(list, u"1.flac"_s);
        list.apply(list.rename(song, u"Song.flac"_s));
        list.apply(list.convert({song}, AudioFormat::mp3).change);
        list.apply(list.move({song}, find(list, u"x"_s), 0).change);
        const Arrangement kept = list.rebased(drive({u"2.mp3"_s, u"x/"_s, u"x/9"_s, u"x/Song.flac=1.flac"_s}));
        QCOMPARE(text(kept), u"2.mp3 x(Song.mp3 9)"_s);
        QCOMPARE(kept.conversion(find(kept, u"Song.mp3"_s)), AudioFormat::mp3);
        QVERIFY(!kept.has_deletions());
        // Nor is one that is wanted under that name, also when it is equal and the song itself is gone.
        Arrangement twins(drive({u"x/"_s, u"y/"_s, u"y/1.flac"_s, u"z/"_s, u"z/1.flac=y/1.flac"_s}));
        const int converted = at(twins, u"z/1.flac"_s);
        twins.apply(twins.convert({converted}, AudioFormat::mp3).change);
        twins.apply(twins.move({converted}, find(twins, u"x"_s), 0).change);
        twins.apply(twins.move({at(twins, u"y/1.flac"_s)}, find(twins, u"x"_s), 1).change);
        const Arrangement left = twins.rebased(drive({u"x/"_s, u"x/1.flac=y/1.flac"_s, u"y/"_s, u"z/"_s}));
        QCOMPARE(text(left), u"x(1.flac) y() z()"_s);
        QVERIFY(left.conversions().empty());
        // Another file of that name is not it.
        const Arrangement other = list.rebased(drive({u"2.mp3"_s, u"x/"_s, u"x/Song.flac=other"_s}));
        QCOMPARE(text(other), u"2.mp3 x(Song.flac)"_s);
        QVERIFY(!other.conversion(find(other, u"Song.flac"_s)));
    }

    // Nor does it lose its place where the write gave it a number, as a new file took the name its conversion freed or as
    // that name was too long for the drive.
    void a_song_that_was_not_converted_is_known_under_a_free_name() {
        Arrangement list(drive({u"a.flac"_s, u"z"_s}));
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::mp3).change);
        list.apply(list.add(Incoming{{file(u"a.flac"_s), file(u"b"_s)}, {}}, top_entry, 1, DuplicatePolicy::leave_out));
        QCOMPARE(text(list), u"a.mp3 a.flac b z"_s);
        // Stopped before the new ones were there. What took the second name as well may be gone by now.
        for (const QString& left : {u"a (2).flac"_s, u"a (3).flac"_s}) {
            const Arrangement kept = list.rebased(drive({u"z"_s, left + u"=a.flac"_s}));
            QCOMPARE(text(kept), text(list));
            QCOMPARE(kept.conversions(), (std::map<AudioFormat, int>{{AudioFormat::mp3, 1}}));
            QCOMPARE(kept.path_on_drive(find(kept, u"a.mp3"_s)), left);
            QVERIFY(!kept.has_deletions());
        }
        // Another file of such a name is not it.
        const Arrangement other = list.rebased(drive({u"z"_s, u"a (2).flac=other"_s}));
        QCOMPARE(text(other), u"a.flac b z a (2).flac"_s);
        QVERIFY(other.conversions().empty());

        constexpr qsizetype longest_name_size = too_long_name_size - 1;
        const QString mp3 = u".mp3"_s;
        const QString numbered_flac = u" (2).flac"_s;
        const QString name = QString(longest_name_size - mp3.size(), u'x') + mp3;
        list.apply(list.rename(find(list, u"a.mp3"_s), name));
        const QString cut = QString(longest_name_size - numbered_flac.size(), u'x') + numbered_flac;
        const Arrangement shortened = list.rebased(drive({u"z"_s, cut + u"=a.flac"_s}));
        QCOMPARE(text(shortened), text(list));
        QCOMPARE(shortened.conversion(find(shortened, name)), AudioFormat::mp3);
        // Nor does one changed since get a name the drive cannot hold.
        QCOMPARE(text(list.rebased(drive({u"a.flac=changed"_s, u"z"_s}))), cut + u" a.flac b z"_s);
    }

    // The song that stands under a number is there, so an older copy of it that is marked for deletion goes: it is not all
    // there is of the song.
    void an_older_copy_goes_beside_a_song_that_was_not_converted() {
        const DriveContents before = songs({u"a.flac"_s, u"old.mp3"_s});
        Arrangement list(before);
        list.apply(list.delete_entries({find(list, u"old.mp3"_s)}));
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::mp3).change);
        list.apply(list.add(Incoming{{file(u"a.flac"_s)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        QCOMPARE(deleted_paths(list.rebased(songs({u"old.mp3"_s, u"a (2).flac=a.flac"_s}))), QStringList{u"old.mp3"_s});
        // Without it that copy may be all there is.
        QVERIFY(!list.rebased(songs({u"old.mp3"_s})).has_deletions());
    }

    // What follows a dot in a name that was typed for a converted song is no ending of its: nothing of the name is lost.
    void a_typed_name_stays_whole_without_the_conversion() {
        for (const QString& typed : {u"Live. A long title without an ending"_s, u"Song Vol. 2"_s}) {
            Arrangement list(drive({u"a.flac"_s, u"z"_s}));
            const int song = find(list, u"a.flac"_s);
            list.apply(list.convert({song}, AudioFormat::mp3).change);
            list.apply(list.rename(song, typed));
            const Arrangement kept = list.rebased(drive({u"z"_s, typed + u".flac=a.flac"_s}));
            QCOMPARE(text(kept), text(list));
            QCOMPARE(kept.conversion(find(kept, typed)), AudioFormat::mp3);
            // A song changed since is no longer converted and gets its own ending behind the name.
            QCOMPARE(text(list.rebased(drive({u"a.flac=changed"_s, u"z"_s}))), typed + u".flac z"_s);
        }
    }

    // What an interrupted write left waiting before the list was made is one of its entries, wherever it lies: it is not
    // what the list wants under the name it waits under.
    void an_entry_that_waited_before_the_list_was_made_is_itself() {
        const DriveContents before = waiting_for(songs({u"1.mp3"_s, u"1 (2).mp3"_s, u"1.flac"_s}), "1 (2).mp3", "1.mp3");
        Arrangement list(before);
        list.apply(list.delete_entries({find(list, u"1.mp3"_s)}));
        const int song = find(list, u"1.flac"_s);
        list.apply(list.convert({song}, AudioFormat::mp3).change);
        // Stopped before anything changed.
        const Arrangement kept = list.rebased(before);
        QCOMPARE(deleted_paths(kept), QStringList{u"1.mp3"_s});
        QCOMPARE(kept.conversion(song), AudioFormat::mp3);
        QCOMPARE(text(kept), text(list));

        // Another program gave their folder the name the list gives it, so the path is another one.
        const auto album = [](const QString& name) {
            return waiting_for(songs({name + u'/', name + u"/1.mp3=y/1.mp3"_s, name + u"/1 (2).mp3=y/1 (2).mp3"_s,
                                      name + u"/1.flac=y/1.flac"_s}),
                               name.toStdString() + "/1 (2).mp3", "1.mp3");
        };
        Arrangement renamed(album(u"y"_s));
        renamed.apply(renamed.delete_entries({at(renamed, u"y/1.mp3"_s)}));
        renamed.apply(renamed.convert({at(renamed, u"y/1.flac"_s)}, AudioFormat::mp3).change);
        renamed.apply(renamed.rename(at(renamed, u"y"_s), u"z"_s));
        QCOMPARE(deleted_paths(renamed.rebased(album(u"z"_s))), QStringList{u"z/1.mp3"_s});
        // It removed the one beside it too, so that this one is listed under its own name.
        const DriveContents alone =
            waiting_for(songs({u"z/"_s, u"z/1.mp3=y/1 (2).mp3"_s, u"z/1.flac=y/1.flac"_s}), "z/1.mp3", "1.mp3");
        QVERIFY(!renamed.rebased(alone).has_deletions());
    }

    void a_folder_that_waited_before_the_list_was_made_is_itself() {
        // Two folders, of which one is to get the files of the other.
        const DriveContents before = waiting_for(
            drive({u"x/"_s, u"x/a"_s, u"x/b"_s, u"x (2)/"_s, u"x (2)/1"_s, u"x (2)/2"_s, u"x (2)/3"_s}), "x (2)", "x");
        Arrangement merged(before);
        const std::vector<int> moved{find(merged, u"1"_s), find(merged, u"2"_s), find(merged, u"3"_s)};
        merged.apply(merged.move(moved, find(merged, u"x"_s), 0).change);
        merged.apply(merged.delete_entries({find(merged, u"b"_s)}));
        const Arrangement kept = merged.rebased(before);
        QCOMPARE(text(kept), text(merged));
        QCOMPARE(deleted_paths(kept), QStringList{u"x/b"_s});

        // It went to a name of its own, and another folder waits now where it did, for the same name.
        Arrangement passed_on(
            waiting_for(drive({u"x/"_s, u"x/a"_s, u"x (2)/"_s, u"x (2)/1"_s, u"y/"_s, u"y/2"_s}), "x (2)", "x"));
        const int other = find(passed_on, u"y"_s);
        passed_on.apply(passed_on.delete_entries({find(passed_on, u"x"_s)}));
        passed_on.apply(passed_on.rename(find(passed_on, u"x (2)"_s), u"z"_s));
        passed_on.apply(passed_on.rename(other, u"x"_s));
        const Arrangement gone_on = passed_on.rebased(waiting_for(
            drive({u"x/"_s, u"x/a"_s, u"x (2)/"_s, u"x (2)/2=y/2"_s, u"z/"_s, u"z/1=x (2)/1"_s}), "x (2)", "x"));
        QCOMPARE(text(gone_on), u"x(a) z(1) x(2)"_s);
        QCOMPARE(deleted_paths(gone_on), QStringList{u"x/"_s});
    }

    // A song that waited in a work folder was brought back, could not be converted to the format its name says, and an equal
    // new one took its old place: it is still the song, not its copy.
    void a_song_that_was_brought_back_is_not_its_own_copy() {
        Arrangement list(
            waiting_for(songs({u"p/"_s, u"p/1.mp3"_s, u"p/1 (2).mp3"_s, u"q/"_s}), "p/1 (2).mp3", "1.mp3"));
        const int song = find(list, u"1 (2).mp3"_s);
        list.set_tags(song, AudioTags{.format = AudioFormat::flac});
        list.apply(list.convert({song}, AudioFormat::mp3).change);
        list.apply(list.move({song}, at(list, u"q"_s), 0).change);
        IncomingEntry equal = file(u"1 (2).mp3"_s);
        equal.size = list.seen().entries.at(static_cast<std::size_t>(song)).size;
        equal.modified = list.modified(song);
        list.apply(list.add(Incoming{{equal}, {}}, at(list, u"p"_s), -1, DuplicatePolicy::leave_out));
        const Arrangement kept =
            list.rebased(songs({u"p/"_s, u"p/1.mp3"_s, u"p/1 (2).mp3"_s, u"q/"_s, u"q/1 (2).mp3=p/1 (2).mp3"_s}));
        QVERIFY(!kept.has_deletions());
        QCOMPARE(kept.conversion(at(kept, u"q/1 (2).mp3"_s)), AudioFormat::mp3);
    }

    // What waited in a work folder for an old entry of its name to go is listed beside that one as "name (2)". It is known
    // by the name it waits under, and goes on to it.
    void a_new_folder_that_waits_for_its_name_is_known_by_it() {
        // With a new song that is there and one that is not, and a song of the drive.
        Arrangement list(drive({u"x/"_s, u"x/1.mp3"_s, u"3.mp3"_s}));
        list.apply(list.delete_entries({find(list, u"x"_s)}));
        list.apply(list.add(Incoming{{folder(u"x"_s), file(u"4.mp3"_s, 0), file(u"5.mp3"_s, 0)}, {}}, top_entry, 0,
                            DuplicatePolicy::leave_out));
        list.apply(list.move({find(list, u"3.mp3"_s)}, at(list, u"x"_s), 0).change);
        DriveContents fresh = waiting_for(
            drive({u"x/"_s, u"x/1.mp3"_s, u"x (2)/"_s, u"x (2)/3.mp3=3.mp3"_s, u"x (2)/4.mp3"_s}), "x (2)", "x");
        fresh.entries.back().size = size_of_new;
        fresh.entries.back().modified = time_of_new;
        const Arrangement kept = list.rebased(fresh);
        QCOMPARE(text(kept), text(list));
        QCOMPARE(deleted_paths(kept), QStringList{u"x/"_s});
        QCOMPARE(kept.path_on_drive(at(kept, u"x"_s)), u"x (2)/"_s);
        QCOMPARE(kept.path_on_drive(at(kept, u"x/4.mp3"_s)), u"x (2)/4.mp3"_s);
        QCOMPARE(kept.entry(at(kept, u"x/5.mp3"_s)).on_drive, no_entry);
        QVERIFY(check_plan(kept));
        // The deleted folder holds a file that nobody marked, so it stays and keeps its name.
        constexpr int old_folder = 1;
        fresh.entries.push_back({.name = "9", .size = 1, .parent = old_folder});
        fresh.entries[old_folder].children.push_back(static_cast<int>(fresh.entries.size()) - 1);
        QCOMPARE(text(list.rebased(fresh)), u"x (2)(3.mp3 4.mp3 5.mp3) x(1.mp3 9)"_s);
    }

    void a_song_that_waits_for_its_name_is_known_by_it() {
        // It takes the name of a converted one, and its own place was taken.
        Arrangement list(drive({u"1.mp3"_s, u"y/"_s, u"y/1.mp3"_s, u"z"_s}));
        const int moved = at(list, u"y/1.mp3"_s);
        list.apply(list.convert({at(list, u"1.mp3"_s)}, AudioFormat::flac).change);
        list.apply(list.move({moved}, top_entry, 0).change);
        DriveContents fresh = drive({u"1.mp3"_s, u"y/"_s, u"z"_s, u"1 (2).mp3=y/1.mp3"_s});
        const Arrangement kept = list.rebased(waiting_for(fresh, "1 (2).mp3", "1.mp3"));
        QCOMPARE(text(kept), u"1.mp3 1.flac y() z"_s);
        QCOMPARE(kept.path_on_drive(at(kept, u"1.mp3"_s)), u"1 (2).mp3"_s);
        QCOMPARE(kept.conversion(at(kept, u"1.flac"_s)), AudioFormat::flac);
        // A file that is really called so waits for nothing, nor does one that lies elsewhere.
        QCOMPARE(text(list.rebased(fresh)), u"1.flac y() z 1 (2).mp3"_s);
        fresh.entries.back().left_at = "../elsewhere/1.mp3";
        QCOMPARE(text(list.rebased(fresh)), u"1.flac y() z 1 (2).mp3"_s);

        // A song that could not be converted waits itself: one that is FLAC under an MP3 name keeps that ending.
        Arrangement misnamed(drive({u"s.mp3"_s, u"t.mp3"_s, u"z"_s}));
        const int song = find(misnamed, u"s.mp3"_s);
        misnamed.set_tags(song, AudioTags{.format = AudioFormat::flac});
        misnamed.apply(misnamed.delete_entries({find(misnamed, u"t.mp3"_s)}));
        misnamed.apply(misnamed.rename(song, u"t.mp3"_s));
        misnamed.apply(misnamed.convert({song}, AudioFormat::mp3).change);
        const Arrangement tried =
            misnamed.rebased(waiting_for(drive({u"t.mp3"_s, u"z"_s, u"t (2).mp3=s.mp3"_s}), "t (2).mp3", "t.mp3"));
        QCOMPARE(text(tried), u"t.mp3 t.mp3 z"_s);
        QCOMPARE(tried.conversion(at(tried, u"t.mp3"_s)), AudioFormat::mp3);
        QCOMPARE(deleted_paths(tried), QStringList{u"t.mp3"_s});
    }

    // A file that was there as it is, under the name the conversion wants, is no converted copy, even of the
    // original's time: the wishes stay, the original stays.
    void a_file_that_was_there_is_no_converted_copy() {
        Arrangement list(drive({u"a.flac"_s, u"a.mp3"_s}));
        list.apply(list.rename(find(list, u"a.mp3"_s), u"b.mp3"_s));
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::mp3).change);
        QCOMPARE(text(list), u"a.mp3 b.mp3"_s);
        const Arrangement kept = list.rebased(drive({u"a.flac"_s, u"a.mp3"_s}));
        QCOMPARE(text(kept), u"a.mp3 b.mp3"_s);
        QCOMPARE(kept.conversion(find(kept, u"a.mp3"_s)), AudioFormat::mp3);
        QCOMPARE(kept.mark(find(kept, u"b.mp3"_s)), Mark::renamed);
        QCOMPARE(kept.replaced_by_conversions().size(), 1U);
        // The plan converts a.flac and keeps the file that was there, renamed.
        const DrivePlan plan = kept.write_plan();
        QCOMPARE(plan.back().name, "a.mp3"s);
        QCOMPARE(plan.at(static_cast<std::size_t>(plan.back().replaces)).name, "a.flac"s);
    }

    // Nor is it one where a folder above it has another name or place by the time the write is stopped: the song that is
    // still to be converted would be deleted.
    void a_file_that_was_there_is_no_converted_copy_in_a_folder_that_changes_data() {
        QTest::addColumn<bool>("moved");
        QTest::addColumn<QString>("old_song");
        QTest::addColumn<std::int64_t>("time");
        for (const bool moved : {false, true}) {
            const QByteArray folder = moved ? "folder moved, " : "folder renamed, ";
            QTest::newRow((folder + "old song deleted").constData()) << moved << u"deleted"_s << time_of_top;
            QTest::newRow((folder + "old song renamed").constData()) << moved << u"renamed"_s << time_of_top;
            QTest::newRow((folder + "old song converted").constData()) << moved << u"converted"_s << time_of_top;
            QTest::newRow((folder + "no clock").constData()) << moved << u"deleted"_s << time_without_clock;
        }
    }

    void a_file_that_was_there_is_no_converted_copy_in_a_folder_that_changes() {
        QFETCH(const bool, moved);
        QFETCH(const QString, old_song);
        QFETCH(const std::int64_t, time);
        DriveContents contents = songs({u"b/"_s, u"x/"_s, u"x/a.mp3"_s, u"x/a.wav"_s});
        contents.entries.back().modified = time;
        Arrangement list(contents);
        const int old = at(list, u"x/a.mp3"_s);
        const int song = at(list, u"x/a.wav"_s);
        if (old_song == u"deleted"_s) {
            list.apply(list.delete_entries({old}));
        } else if (old_song == u"renamed"_s) {
            list.apply(list.rename(old, u"a old.mp3"_s));
        } else {
            list.apply(list.convert({old}, AudioFormat::flac).change);
        }
        list.apply(list.convert({song}, AudioFormat::mp3).change);
        const int folder = at(list, u"x"_s);
        list.apply(moved ? list.move({folder}, at(list, u"b"_s), 0).change : list.rename(folder, u"Album"_s));
        add_new(list, u"new"_s, top_entry);
        // The folder is in its place, and nothing else is done.
        DriveContents fresh = moved ? songs({u"b/"_s, u"b/x/"_s, u"b/x/a.mp3=x/a.mp3"_s, u"b/x/a.wav=x/a.wav"_s})
                                    : songs({u"b/"_s, u"Album/"_s, u"Album/a.mp3=x/a.mp3"_s, u"Album/a.wav=x/a.wav"_s});
        fresh.entries.back().modified = time;
        const Arrangement kept = list.rebased(fresh);
        const int still_to_convert = static_cast<int>(fresh.entries.size()) - 1;
        QVERIFY(!kept.is_deleted(still_to_convert));
        QCOMPARE(kept.conversion(still_to_convert), AudioFormat::mp3);
        int stops = 0;
        QVERIFY(comes_through_every_stop(list, stops, list.name(song)));
    }

    // Two folders swap their names, and nothing but the songs' places tells them apart; a song is converted into one
    // under the name of a song that leaves with the other.
    void a_song_converted_into_a_folder_that_swaps_its_name_is_kept() {
        Arrangement list(songs({u"x/"_s, u"x/1.flac"_s, u"y/"_s, u"y/CD1/"_s, u"z/"_s, u"z/CD1/"_s, u"z/1.mp3"_s}));
        const int song = at(list, u"x/1.flac"_s);
        list.apply(list.convert({song}, AudioFormat::mp3).change);
        list.apply(list.move({song}, at(list, u"y"_s), 0).change);
        swap_names(list, u"y"_s, u"z"_s);
        add_new(list, u"new"_s, top_entry);
        int stops = 0;
        QVERIFY(comes_through_every_stop(list, stops, u"swapped"_s));
    }

    // A converted copy is known also where the drive holds an equal one in another folder: the song is not converted twice.
    void a_converted_copy_is_known_beside_an_equal_one_elsewhere() {
        const Held copy = converted_copy(size_on_drive, time_of_top);
        const auto with_copy_at = [&copy](DriveContents contents, std::size_t entry) {
            contents.entries.at(entry).size = copy->first;
            return contents;
        };
        constexpr std::size_t backup = 4;
        Arrangement list(with_copy_at(songs({u"x/"_s, u"x/1.flac"_s, u"b/"_s, u"b/1.mp3"_s}), backup));
        const int song = at(list, u"x/1.flac"_s);
        list.apply(list.convert({song}, AudioFormat::mp3).change);
        list.apply(list.rename(at(list, u"b"_s), u"c"_s));
        const Arrangement kept = list.rebased(with_copy_at(
            with_copy_at(songs({u"x/"_s, u"x/1.flac"_s, u"c/"_s, u"c/1.mp3"_s, u"x/1.mp3"_s}), backup), backup + 1));
        QCOMPARE(text(kept), u"x(1.mp3 1.flac) c(1.mp3)"_s);
        QVERIFY(kept.is_deleted(at(Arrangement(kept.seen()), u"x/1.flac"_s)));
        QVERIFY(kept.conversions().empty());
    }

    // Another program put a file under the name the conversion wants before anything was written: one the user marked for
    // deletion elsewhere, or one without a date, as the song. The song is not converted yet, so it stays.
    void a_file_another_program_put_there_is_no_converted_copy() {
        Arrangement list(songs({u"x/"_s, u"x/1.flac"_s, u"b/"_s, u"b/1.mp3"_s}));
        list.apply(list.convert({at(list, u"x/1.flac"_s)}, AudioFormat::mp3).change);
        list.apply(list.delete_entries({at(list, u"b/1.mp3"_s)}));
        const Arrangement moved = list.rebased(songs({u"x/"_s, u"x/1.flac"_s, u"b/"_s, u"x/1.mp3=b/1.mp3"_s}));
        QVERIFY(!moved.is_deleted(at(Arrangement(moved.seen()), u"x/1.flac"_s)));

        // exFAT reads an empty date as one before 1980, and gives a file copied to it 1980's first.
        constexpr std::int64_t empty_date = 312'768'000;
        constexpr std::int64_t start_of_1980 = 315'532'800;
        DriveContents contents = songs({u"1.flac"_s});
        contents.entries.back().modified = empty_date;
        Arrangement undated(contents);
        undated.apply(undated.convert({at(undated, u"1.flac"_s)}, AudioFormat::mp3).change);
        DriveContents fresh = songs({u"1.flac"_s, u"1.mp3"_s});
        fresh.entries.at(1).modified = empty_date;
        fresh.entries.at(2).modified = start_of_1980;
        QVERIFY(undated.rebased(fresh).deletions().empty());
    }

    // The converted copy is there, and another program changed the song since without changing its size: it stays, also
    // where the time it had tells nothing.
    void a_song_changed_after_its_copy_was_made_is_not_deleted() {
        DriveContents contents = songs({u"1.flac"_s});
        contents.entries.back().modified = time_without_clock;
        Arrangement list(contents);
        list.apply(list.convert({at(list, u"1.flac"_s)}, AudioFormat::mp3).change);
        DriveContents fresh = songs({u"1.flac"_s, u"1.mp3"_s});
        fresh.entries.at(1).modified = time_of_top;
        fresh.entries.at(2).modified = time_without_clock;
        fresh.entries.at(2).size = size_on_drive / 2;
        QVERIFY(list.rebased(fresh).deletions().empty());
        // Unchanged it stays too: any other undated file under that name would look the same. The list takes the copy for it.
        fresh.entries.at(1).modified = time_without_clock;
        const Arrangement beside = list.rebased(fresh);
        QVERIFY(beside.deletions().empty());
        QVERIFY(beside.conversions().empty());
        QCOMPARE(text(beside), u"1.mp3 1.flac"_s);
        // Changed in its size alone, as by a program that keeps the time, it stays.
        fresh.entries.at(1).size += 1;
        QVERIFY(list.rebased(fresh).deletions().empty());
    }

    // A new file waits for an old one of its name to go, and is listed beside that one under the very name the converted
    // copy of another song is to have: it is not the copy.
    void a_file_listed_under_a_free_name_is_not_what_is_wanted_there() {
        Arrangement list(songs({u"1.mp3"_s, u"1 (2).flac"_s}));
        const int song = find(list, u"1 (2).flac"_s);
        list.apply(list.delete_entries({find(list, u"1.mp3"_s)}));
        IncomingEntry added = file(u"1.mp3"_s);
        added.modified = time_of_top;
        list.apply(list.add(Incoming{{added}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        list.apply(list.convert({song}, AudioFormat::mp3).change);
        // Pulled out when the new file was copied.
        DriveContents fresh = songs({u"1.mp3"_s, u"1 (2).flac"_s, u"1 (2).mp3=new"_s});
        fresh.entries.back().size = size_of_new;
        const Arrangement kept = list.rebased(waiting_for(fresh, "1 (2).mp3", "1.mp3"));
        QCOMPARE(deleted_paths(kept), QStringList{u"1.mp3"_s});
        QCOMPARE(kept.conversion(find(Arrangement(fresh), u"1 (2).flac"_s)), AudioFormat::mp3);
        QCOMPARE(kept.path_on_drive(at(kept, u"1.mp3"_s)), u"1 (2).mp3"_s);
    }

    void the_copy_that_lies_where_an_earlier_one_did_is_not_deleted_data() {
        QTest::addColumn<std::int64_t>("time_of_old");
        QTest::newRow("old song of another time") << time_of_top - time_later;
        QTest::newRow("old song of the same time") << time_of_top;
    }

    // A write that was pulled out left the converted copy of a song waiting for the old one to go. Both were deleted in the
    // list and the song converted again, and the next write was pulled out when the song itself was gone and the old one
    // was not: the new copy lies where the earlier one did, as large and as old, and is all there is of the song.
    void the_copy_that_lies_where_an_earlier_one_did_is_not_deleted() {
        QFETCH(const std::int64_t, time_of_old);
        const auto left = [time_of_old](DriveContents contents) {
            contents.entries.at(1).modified = time_of_old;
            return waiting_for(std::move(contents), "1 (2).mp3", "1.mp3");
        };
        Arrangement list(left(songs({u"1.mp3"_s, u"1.flac"_s, u"1 (2).mp3"_s})));
        list.apply(list.delete_entries({find(list, u"1.mp3"_s), find(list, u"1 (2).mp3"_s)}));
        list.apply(list.convert({find(list, u"1.flac"_s)}, AudioFormat::mp3).change);
        const Arrangement kept = list.rebased(left(songs({u"1.mp3"_s, u"1 (2).mp3"_s})));
        QVERIFY(!deleted_paths(kept).contains(u"1 (2).mp3"_s));
        // As long as the song is there, the earlier copy goes.
        QCOMPARE(deleted_paths(list.rebased(list.seen())), (QStringList{u"1.mp3"_s, u"1 (2).mp3"_s}));
    }

    // Another program gave a file of the song's time the name its converted copy is to have, before there was a copy.
    void a_file_another_program_renamed_is_no_converted_copy() {
        Arrangement list(songs({u"1.flac"_s, u"2.mp3"_s}));
        list.apply(list.convert({find(list, u"1.flac"_s)}, AudioFormat::mp3).change);
        DriveContents fresh = songs({u"1.flac"_s, u"1.mp3=2.mp3"_s});
        QVERIFY(list.rebased(fresh).deletions().empty());
        // It changed its tags as well and kept its time.
        fresh.entries.back().size += 1;
        QVERIFY(list.rebased(fresh).deletions().empty());
    }

    // A folder that waited before the list was made is itself also after another program changed what is in it.
    void a_folder_that_waited_and_was_changed_keeps_its_wishes() {
        Arrangement list(waiting_for(drive({u"x/"_s, u"x/1"_s, u"x (2)/"_s, u"x (2)/2"_s}), "x (2)", "x"));
        list.apply(list.rename(find(list, u"x (2)"_s), u"y"_s));
        add_new(list, u"new"_s, at(list, u"y"_s));
        const Arrangement kept =
            list.rebased(waiting_for(drive({u"x/"_s, u"x/1"_s, u"x (2)/"_s, u"x (2)/2"_s, u"x (2)/3"_s}), "x (2)", "x"));
        QCOMPARE(text(kept), u"x(1) y(new 2 3)"_s);
    }

    // A song without a date that is gone keeps no other song's mark from being carried over.
    void an_undated_song_that_is_gone_leaves_the_marks_of_others() {
        DriveContents contents = songs({u"1.flac"_s, u"2.mp3"_s});
        contents.entries.at(1).modified = time_without_clock;
        Arrangement list(contents);
        list.apply(list.convert({find(list, u"1.flac"_s)}, AudioFormat::mp3).change);
        list.apply(list.delete_entries({find(list, u"2.mp3"_s)}));
        QCOMPARE(deleted_paths(list.rebased(songs({u"2.mp3"_s}))), QStringList{u"2.mp3"_s});
    }

    // A song goes for its converted copy only as long as that is there: another program may delete or change the copy after
    // the list was carried over.
    void a_song_stays_once_its_converted_copy_is_gone() {
        Arrangement list(songs({u"1.flac"_s}));
        list.apply(list.convert({find(list, u"1.flac"_s)}, AudioFormat::mp3).change);
        const DriveContents both = songs({u"1.flac"_s, u"1.mp3"_s});
        const Arrangement kept = list.rebased(both);
        QCOMPARE(deleted_paths(kept), QStringList{u"1.flac"_s});
        const Arrangement again = kept.rebased(both);
        QCOMPARE(deleted_paths(again), QStringList{u"1.flac"_s});
        QVERIFY(again.rebased(songs({u"1.flac"_s})).deletions().empty());
        DriveContents changed = both;
        changed.entries.back().size += 1;
        QVERIFY(again.rebased(changed).deletions().empty());
    }

    // It still goes when the user marked the copy as well, or had it converted once more, and that write was stopped too.
    void a_song_goes_with_a_copy_that_was_marked_or_converted_again() {
        Arrangement list(songs({u"1.flac"_s}));
        list.apply(list.convert({find(list, u"1.flac"_s)}, AudioFormat::mp3).change);
        const Arrangement kept = list.rebased(songs({u"1.flac"_s, u"1.mp3"_s}));
        Arrangement both_marked = kept;
        both_marked.apply(both_marked.delete_entries({find(both_marked, u"1.mp3"_s)}));
        QCOMPARE(deleted_paths(both_marked.rebased(songs({u"1.flac"_s}))), QStringList{u"1.flac"_s});

        Arrangement again = kept;
        const int copy = find(again, u"1.mp3"_s);
        again.apply(again.rename(copy, u"2.mp3"_s));
        again.apply(again.convert({copy}, AudioFormat::flac).change);
        QCOMPARE(deleted_paths(again.rebased(songs({u"1.flac"_s, u"1.mp3"_s, u"2.flac"_s}))),
                 (QStringList{u"1.flac"_s, u"1.mp3"_s}));
    }

    // Two songs as large and as old as each other cannot be told apart where their folders may have swapped names.
    void a_song_that_had_its_equal_stays_beside_its_copy() {
        DriveContents contents = songs({u"1.flac"_s, u"2.flac"_s});
        contents.entries.at(2).size = contents.entries.at(1).size;
        Arrangement list(contents);
        list.apply(list.convert({find(list, u"1.flac"_s)}, AudioFormat::mp3).change);
        DriveContents fresh = songs({u"1.flac"_s, u"2.flac"_s, u"1.mp3"_s});
        fresh.entries.at(2).size = fresh.entries.at(1).size;
        fresh.entries.at(3).size = fresh.entries.at(1).size + 1;
        QVERIFY(list.rebased(fresh).deletions().empty());
    }

    // One song takes the place of a deleted one and a new file that of the song, all as large and as old as each other:
    // whether that was done cannot be told, so what lies there may be the song.
    void a_song_that_may_have_taken_the_place_of_a_deleted_one_stays() {
        DriveContents contents = songs({u"1.wav"_s, u"2.wav"_s});
        contents.entries.at(2).size = contents.entries.at(1).size;
        Arrangement list(contents);
        const int second = find(list, u"2.wav"_s);
        list.apply(list.delete_entries({find(list, u"1.wav"_s)}));
        list.apply(list.rename(second, u"1.wav"_s));
        // As long as nothing comes to its own place, it lies there or not.
        QCOMPARE(deleted_paths(list.rebased(contents)), QStringList{u"1.wav"_s});
        IncomingEntry added = file(u"2.wav"_s);
        added.size = contents.entries.at(1).size;
        added.modified = contents.entries.at(1).modified;
        list.apply(list.add(Incoming{{added}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QVERIFY(list.rebased(contents).deletions().empty());
    }

    // A song is gone, its copy came to the place of an earlier one marked for deletion, and an equal song lies where one
    // that could not be converted would be left: that is no sign of the song.
    void a_copy_stays_when_an_equal_song_lies_where_its_own_would_be_left() {
        const auto equal = [](DriveContents contents, std::size_t one, std::size_t other) {
            contents.entries.at(one).size = contents.entries.at(other).size;
            return contents;
        };
        Arrangement list(equal(songs({u"1.flac"_s, u"2.flac"_s, u"1.mp3"_s}), 2, 1));
        const int first = find(list, u"1.flac"_s);
        const int second = find(list, u"2.flac"_s);
        list.apply(list.delete_entries({find(list, u"1.mp3"_s)}));
        list.apply(list.rename(first, u"3.flac"_s));
        list.apply(list.convert({first}, AudioFormat::mp3).change);
        list.apply(list.rename(second, u"1.flac"_s));
        list.apply(list.convert({second}, AudioFormat::mp3).change);
        const Arrangement kept = list.rebased(songs({u"1.flac"_s, u"3.mp3"_s, u"1.mp3"_s}));
        QVERIFY(!deleted_paths(kept).contains(u"1.mp3"_s));
    }

    // The converted copy came to the place of an earlier one marked for deletion, and a new file equal to the song to the
    // song's own place: the song is gone, and the copy is all there is of it.
    void a_copy_stays_when_an_equal_new_file_took_the_place_of_its_song() {
        const DriveContents contents = songs({u"1.flac"_s, u"1.mp3"_s});
        Arrangement list(contents);
        list.apply(list.delete_entries({find(list, u"1.mp3"_s)}));
        list.apply(list.convert({find(list, u"1.flac"_s)}, AudioFormat::mp3).change);
        IncomingEntry added = file(u"1.flac"_s);
        added.size = contents.entries.at(1).size;
        added.modified = contents.entries.at(1).modified;
        list.apply(list.add(Incoming{{added}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QVERIFY(!deleted_paths(list.rebased(contents)).contains(u"1.mp3"_s));
    }

    // The same where the copy came to the place of another song that was converted too, as large as that and as old.
    void a_copy_in_the_place_of_a_converted_song_is_not_deleted() {
        const DriveContents contents = songs({u"1.mp3"_s, u"2.flac"_s});
        Arrangement list(contents);
        const int first = find(list, u"1.mp3"_s);
        const int second = find(list, u"2.flac"_s);
        list.apply(list.rename(first, u"3.mp3"_s));
        list.apply(list.convert({first}, AudioFormat::flac).change);
        list.apply(list.rename(second, u"1.flac"_s));
        list.apply(list.convert({second}, AudioFormat::mp3).change);
        IncomingEntry added = file(u"2.flac"_s);
        added.size = contents.entries.at(2).size;
        added.modified = contents.entries.at(2).modified;
        list.apply(list.add(Incoming{{added}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QVERIFY(list.rebased(songs({u"1.mp3"_s, u"2.flac"_s, u"3.flac"_s})).deletions().empty());
    }

    // Another recording, as large and with a date, came to the place of an undated one marked for deletion.
    void another_file_in_the_place_of_an_undated_one_is_not_deleted() {
        DriveContents contents = songs({u"1.wav"_s, u"2.wav"_s});
        contents.entries.at(1).modified = time_without_clock;
        Arrangement list(contents);
        list.apply(list.delete_entries({find(list, u"1.wav"_s)}));
        QCOMPARE(deleted_paths(list.rebased(contents)), QStringList{u"1.wav"_s});
        contents.entries.at(1).modified = time_of_top;
        QVERIFY(list.rebased(contents).deletions().empty());
    }

    // A folder has the name of a deleted one by now, and another program changed its only file: nothing tells the two
    // apart, and the one that stays keeps its wishes.
    void a_folder_in_the_place_of_a_deleted_one_stays_when_nothing_tells() {
        Arrangement list(drive({u"A/"_s, u"A/1"_s, u"D/"_s}));
        list.apply(list.delete_entries({find(list, u"D"_s)}));
        const int folder = find(list, u"A"_s);
        list.apply(list.rename(folder, u"D"_s));
        add_new(list, u"n"_s, folder);
        QStringList dropped;
        const Arrangement kept = list.rebased(drive({u"D/"_s, u"D/1=changed"_s}), nullptr, &dropped);
        QCOMPARE(text(kept), u"D(n 1)"_s);
        QVERIFY(dropped.isEmpty());
        QVERIFY(kept.deletions().empty());
    }

    // Two albums whose folders are called the same inside swap their names: what is in those tells them apart.
    void folders_that_swap_names_are_told_apart_by_what_their_folders_hold() {
        Arrangement list(songs({u"a/"_s, u"a/CD1/"_s, u"a/CD1/1"_s, u"b/"_s, u"b/CD1/"_s, u"b/CD1/1"_s, u"b/2"_s}));
        swap_names(list, u"a"_s, u"b"_s);
        add_new(list, u"n"_s, at(list, u"a"_s));
        add_new(list, u"m"_s, at(list, u"b"_s));
        int stops = 0;
        QVERIFY(comes_through_every_stop(list, stops, u"albums"_s));
        // One of them holds nothing, and is told by what the other one holds.
        Arrangement empty(songs({u"a/"_s, u"b/"_s, u"b/1"_s}));
        swap_names(empty, u"a"_s, u"b"_s);
        add_new(empty, u"n"_s, at(empty, u"b"_s));
        QVERIFY(comes_through_every_stop(empty, stops, u"empty"_s));
    }

    // A folder in a folder that passes its name on, moved from the one that has the name now.
    void a_folder_from_one_that_passes_its_name_on_speaks_for_one_of_them() {
        Arrangement list(songs({u"x/"_s, u"x/1"_s, u"x/s/"_s, u"y/"_s, u"y/2"_s, u"y/s/"_s, u"y/s/3"_s}));
        list.apply(list.delete_entries({at(list, u"x/s"_s), at(list, u"y/2"_s)}));
        list.apply(list.move({at(list, u"y/s"_s)}, at(list, u"x"_s), 0).change);
        list.apply(list.rename(at(list, u"y"_s), u"9"_s));
        list.apply(list.rename(at(list, u"x"_s), u"y"_s));
        int stops = 0;
        QVERIFY(comes_through_every_stop(list, stops, u"passed on"_s));
    }

    // What was read of the source is not true of its converted copy, nor of another file of its name.
    void a_file_that_is_another_one_now_has_its_tags_read_again() {
        const AudioTags flac{.format = AudioFormat::flac, .title = u"Song"_s, .length = song_length};
        Arrangement list(drive({u"d.flac"_s, u"same.flac"_s, u"edited.flac"_s}));
        IncomingEntry added = file(u"n.flac"_s);
        list.apply(list.add(Incoming{{added}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        for (const int entry : list.children(top_entry)) {
            list.set_tags(entry, flac);
        }
        list.apply(list.convert({find(list, u"d.flac"_s), find(list, u"n.flac"_s)}, AudioFormat::mp3).change);
        // Stopped once both copies were whole; one happens to be as large as its source.
        DriveContents fresh = drive({u"d.flac"_s, u"same.flac"_s, u"edited.flac"_s, u"d.mp3"_s, u"n.mp3"_s});
        fresh.entries.at(3).size += 1;
        fresh.entries.at(4).modified = fresh.entries.at(1).modified;
        fresh.entries.at(4).size = fresh.entries.at(1).size;
        fresh.entries.back().modified = time_of_new;
        fresh.entries.back().size = size_of_new;
        Arrangement kept = list.rebased(fresh);
        QCOMPARE(text(kept), u"d.mp3 same.flac edited.flac n.mp3 d.flac"_s);
        QVERIFY(kept.tags(find(kept, u"same.flac"_s)).has_value());
        QVERIFY(!kept.tags(find(kept, u"edited.flac"_s)).has_value());
        for (const QString& name : {u"d.mp3"_s, u"n.mp3"_s}) {
            const int song = find(kept, name);
            QVERIFY(!kept.tags(song).has_value());
            QCOMPARE(kept.source_format(song), AudioFormat::mp3);
            QCOMPARE(kept.convert({song}, AudioFormat::mp3).same_format, 1);
            kept.apply(kept.convert({song}, AudioFormat::ogg_vorbis).change);
            QVERIFY(kept.loses_more(song));
        }
        // Nothing was written yet: the original is still what was read.
        const Arrangement again = list.rebased(list.seen());
        QCOMPARE(again.source_format(find(again, u"d.mp3"_s)), AudioFormat::flac);
        QVERIFY(again.tags(find(again, u"d.mp3"_s)).has_value());
        QVERIFY(again.tags(find(again, u"n.mp3"_s)).has_value());
    }

    void a_moved_entry_whose_name_is_taken_meanwhile_goes_back_to_its_place() {
        Arrangement list(drive({u"d"_s, u"A"_s, u"c"_s, u"b/"_s, u"b/e"_s, u"e/"_s}));
        list.apply(list.move({find(list, u"A"_s)}, find(list, u"b"_s), 0).change);
        const DriveContents fresh = drive({u"d"_s, u"A"_s, u"c"_s, u"b/"_s, u"b/e"_s, u"b/a"_s, u"e/"_s});
        const Arrangement kept = list.rebased(fresh);
        QVERIFY(check_plan(kept));
        QCOMPARE(text(kept), u"d A c b(e a) e()"_s);
        QVERIFY(!kept.differs_from_drive());
        // The first of a folder goes back to its front.
        Arrangement first(drive({u"A"_s, u"c"_s, u"b/"_s}));
        first.apply(first.move({find(first, u"A"_s)}, find(first, u"b"_s), 0).change);
        QCOMPARE(text(first.rebased(drive({u"A"_s, u"c"_s, u"b/"_s, u"b/a"_s}))), u"A c b(a)"_s);
        // A folder that was to go stays for it.
        Arrangement emptied(drive({u"p/"_s, u"p/A"_s, u"b/"_s}));
        emptied.apply(emptied.move({find(emptied, u"A"_s)}, find(emptied, u"b"_s), 0).change);
        emptied.apply(emptied.delete_entries({find(emptied, u"p"_s)}));
        const Arrangement still = emptied.rebased(drive({u"p/"_s, u"p/A"_s, u"b/"_s, u"b/a"_s}));
        QVERIFY(check_plan(still));
        QCOMPARE(text(still), u"p(A) b(a)"_s);
        QVERIFY(!still.has_deletions());
    }

    void a_name_given_in_a_new_folder_that_is_gone_is_not_held_twice() {
        Arrangement list(drive({u"F/"_s, u"a.mp3"_s, u"b.mp3"_s}));
        list.apply(list.add(Incoming{{folder(u"N"_s)}, {}}, find(list, u"F"_s), 0, DuplicatePolicy::leave_out));
        const int song = find(list, u"a.mp3"_s);
        list.apply(list.move({song}, find(list, u"N"_s), 0).change);
        list.apply(list.rename(song, u"b.mp3"_s));
        const Arrangement kept = list.rebased(drive({u"a.mp3"_s, u"b.mp3"_s}));
        QVERIFY(check_plan(kept));
        // Its wanted folder is gone: behind the others, under its own name.
        QCOMPARE(text(kept), u"b.mp3 a.mp3"_s);
    }

    // Its own name is one of those that it cannot have where it is wanted, once the one it was given is taken there.
    void an_entry_that_loses_its_given_name_makes_no_trash() {
        for (const QString& name : {u".Trash-1"_s, u"TIDYSTK3"_s}) {
            Arrangement list(drive({u"x/"_s, u"x/%1/"_s.arg(name), u"x/%1/f"_s.arg(name)}));
            const int moved = find(list, name);
            list.apply(list.rename(moved, u"T"_s));
            list.apply(list.move({moved}, top_entry, -1).change);
            QCOMPARE(text(list), u"x() T(f)"_s);
            const Arrangement kept = list.rebased(drive({u"x/"_s, u"x/%1/"_s.arg(name), u"x/%1/f"_s.arg(name), u"T"_s}));
            QCOMPARE(text(kept), u"x(%1(f)) T"_s.arg(name));
            QVERIFY(check_plan(kept));
        }
    }

    void a_song_that_is_no_longer_converted_shares_no_name_in_a_new_folder() {
        const DriveContents before = drive({u"a.flac"_s});
        Arrangement list(before);
        list.apply(list.add(Incoming{{folder(u"N"_s)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const int song = find(list, u"a.flac"_s);
        const int album = find(list, u"N"_s);
        list.apply(list.move({song}, album, 0).change);
        list.apply(list.convert({song}, AudioFormat::mp3).change);
        list.apply(list.add(Incoming{{file(u"a.flac"_s)}, {}}, album, -1, DuplicatePolicy::leave_out));
        QCOMPARE(text(list), u"N(a.mp3 a.flac)"_s);
        DriveContents changed = before;
        changed.entries.at(1).size += 1;
        const Arrangement kept = list.rebased(changed);
        QVERIFY(check_plan(kept));
        QCOMPARE(text(kept), u"N(a.flac a (2).flac)"_s);
        QCOMPARE(kept.entry(find(kept, u"a.flac"_s)).on_drive, 1);
    }

    // Another program changed a song that was renamed and converted, so it falls back to its own ending, and that name is
    // the one of a song moved beside it: the name a song has on the drive wins over the one the list gave.
    void a_name_kept_wins_over_one_given() {
        const DriveContents before = drive({u"b/"_s, u"b/t.flac"_s, u"s.flac"_s});
        Arrangement list(before);
        const int converted = find(list, u"t.flac"_s);
        const int moved = find(list, u"s.flac"_s);
        list.apply(list.rename(converted, u"s.flac"_s));
        list.apply(list.convert({converted}, AudioFormat::mp3).change);
        list.apply(list.move({moved}, find(list, u"b"_s), 0).change);
        QCOMPARE(text(list), u"b(s.flac s.mp3)"_s);
        DriveContents fresh = before;
        fresh.entries.at(static_cast<std::size_t>(converted)).size += 1;
        const Arrangement kept = list.rebased(fresh);
        QVERIFY(check_plan(kept));
        QCOMPARE(text(kept), u"b(s.flac t.flac)"_s);
        QCOMPARE(kept.entry(find(kept, u"s.flac"_s)).on_drive, moved);
    }

    // The drive may tell apart two names that are one to the list: they stay side by side.
    void names_side_by_side_on_the_drive_are_left_alone() {
        Arrangement list(drive({u"A"_s, u"a"_s, u"z"_s}));
        list.apply(list.move({find(list, u"z"_s)}, top_entry, 0).change);
        QCOMPARE(text(list.rebased(drive({u"A"_s, u"a"_s, u"z"_s, u"new"_s}))), u"z A a new"_s);
    }

    void names_the_new_files_whose_folder_is_gone() {
        Arrangement list(drive({u"a"_s, u"x/"_s}));
        list.apply(list.add(Incoming{{file(u"1"_s), folder(u"N"_s), file(u"2"_s, 1)}, {}}, at(list, u"x"_s), -1,
                            DuplicatePolicy::leave_out));
        add_new(list, u"3"_s, top_entry);
        QStringList dropped;
        QCOMPARE(text(list.rebased(drive({u"a"_s}), nullptr, &dropped)), u"3 a"_s);
        QCOMPARE(dropped, (QStringList{u"1"_s, u"N"_s}));
        QCOMPARE(text(list.rebased(list.seen(), nullptr, &dropped)), u"3 a x(1 N(2))"_s);
        QVERIFY(dropped.isEmpty());
        // The user deleted the folder with them in it.
        list.apply(list.delete_entries({at(list, u"x"_s)}));
        QCOMPARE(text(list.rebased(drive({u"a"_s}), nullptr, &dropped)), u"3 a"_s);
        QVERIFY(dropped.isEmpty());
    }

    void tells_when_the_wishes_cannot_be_carried_over() {
        Arrangement list(drive({u"X/"_s, u"A/"_s, u"A/B/"_s}));
        const int inner = find(list, u"B"_s);
        const int outer = find(list, u"A"_s);
        list.apply(list.move({inner}, find(list, u"X"_s), 0).change);
        list.apply(list.move({outer}, inner, 0).change);
        QCOMPARE(text(list), u"X(B(A()))"_s);
        bool carried_over = false;
        QCOMPARE(text(list.rebased(list.seen(), &carried_over)), u"X(B(A()))"_s);
        QVERIFY(carried_over);
        // X is gone: B would go back into A, which is in B.
        const Arrangement plain = list.rebased(drive({u"A/"_s, u"A/B/"_s}), &carried_over);
        QVERIFY(!carried_over);
        QCOMPARE(text(plain), u"A(B())"_s);
        QVERIFY(!plain.differs_from_drive());
        QVERIFY(!Arrangement().rebased(drive({u"a"_s}), &carried_over).differs_from_drive());
        QVERIFY(carried_over);
    }

    // Random lists, over which another program adds entries of names the lists use, and removes others: no name is held
    // twice, nothing goes that the user did not choose, and no new file is forgotten.
    void random_changes_by_another_program_keep_to_the_wishes_data() {
        QTest::addColumn<bool>("with_conversions");
        QTest::newRow("twins") << false;
        QTest::newRow("conversions") << true;
    }

    void random_changes_by_another_program_keep_to_the_wishes() {
        QFETCH(const bool, with_conversions);
        constexpr int lists = 2000;
        std::mt19937 random(seed); // NOLINT(bugprone-random-generator-seed): the same lists each run
        const QStringList names = with_conversions
                                      ? QStringList{u"1.flac"_s, u"1.mp3"_s, u"x"_s, u"y"_s, u"s"_s, u"Album"_s, u"new 1.mp3"_s}
                                      : QStringList{u"1"_s, u"2"_s, u"3"_s, u"x"_s, u"y"_s, u"s"_s, u"new"_s};
        int given_up = 0;
        for (int round = 0; round < lists; ++round) {
            const Arrangement list = with_conversions ? song_wishes(random) : twin_wishes(random);
            Tree tree = tree_of(list.seen());
            change_by_another_program(tree, names, random);
            bool carried_over = true;
            QStringList dropped;
            const Arrangement kept = list.rebased(contents_of(tree), &carried_over, &dropped);
            const QString told = u"list %1: %2 became %3"_s.arg(round).arg(text(list), text(kept));
            QVERIFY2(check_plan(kept), qPrintable(told));
            QVERIFY2(deletes_only_what_was_marked(list, kept), qPrintable(told));
            if (carried_over) {
                QVERIFY2(still_brings_new_files(list, kept, dropped), qPrintable(told));
            } else {
                ++given_up;
            }
        }
        QVERIFY2(given_up < lists / 100, qPrintable(QString::number(given_up)));
    }

    // Another program put a file of its own under the name of a new one: the new one is still to come, beside it.
    void another_file_of_a_new_ones_name_is_not_taken_for_it_data() {
        QTest::addColumn<bool>("converted");
        QTest::addColumn<std::uintmax_t>("size");
        QTest::addColumn<std::int64_t>("time");
        QTest::newRow("another size") << false << size_on_drive << time_of_new;
        QTest::newRow("another time") << false << size_of_new << time_of_new + time_later;
        QTest::newRow("another time, converted") << true << size_of_new << time_of_new + time_later;
    }

    void another_file_of_a_new_ones_name_is_not_taken_for_it() {
        QFETCH(const bool, converted);
        QFETCH(const std::uintmax_t, size);
        QFETCH(const std::int64_t, time);
        Arrangement list(drive({u"a"_s}));
        add_new(list, converted ? u"new.flac"_s : u"new.mp3"_s, top_entry);
        if (converted) {
            list.apply(list.convert({find(list, u"new.flac"_s)}, AudioFormat::mp3).change);
        }
        DriveContents fresh = drive({u"a"_s, u"new.mp3"_s});
        fresh.entries.back().size = size;
        fresh.entries.back().modified = time;
        const Arrangement kept = list.rebased(fresh);
        QCOMPARE(text(kept), u"new (2).mp3 a new.mp3"_s);
        QCOMPARE(kept.entry(find(kept, u"new (2).mp3"_s)).source, list.entry(find(list, u"new.mp3"_s)).source);
        QVERIFY(!kept.has_deletions());
    }

    // FAT holds a time in steps of two seconds and none before 1980: a new file is known by the time it has there.
    void a_new_file_is_known_by_its_time_on_fat_data() {
        QTest::addColumn<std::int64_t>("on_computer");
        QTest::addColumn<std::int64_t>("on_drive");
        QTest::addColumn<bool>("is_copy");
        const std::int64_t odd = time_of_new + 1;
        QTest::newRow("rounded down") << odd << time_on_fat(odd) << true;
        QTest::newRow("rounded up") << odd << time_on_fat(odd) + fat_time_step << true;
        QTest::newRow("a step on") << time_of_new << time_of_new + fat_time_step << true;
        QTest::newRow("more than a step on") << time_of_new << time_of_new + fat_time_step + 1 << false;
        QTest::newRow("before 1980") << time_before_fat << time_on_fat(time_before_fat) << true;
    }

    void a_new_file_is_known_by_its_time_on_fat() {
        QFETCH(const std::int64_t, on_computer);
        QFETCH(const std::int64_t, on_drive);
        QFETCH(const bool, is_copy);
        Arrangement list(drive({u"a"_s}));
        IncomingEntry added = file(u"new"_s);
        added.modified = on_computer;
        list.apply(list.add(Incoming{{added}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        DriveContents fresh = drive({u"a"_s, u"new"_s});
        fresh.entries.back().size = size_of_new;
        fresh.entries.back().modified = on_drive;
        const Arrangement kept = list.rebased(fresh);
        QCOMPARE(kept.differs_from_drive(), !is_copy);
        QCOMPARE(kept.shown_entries().size(), fresh.entries.size() + (is_copy ? 0 : 1));
    }

    // The window waits for each of these. Eight times the files may take some eight times as long, not sixty-four.
    void thousands_of_files_in_one_folder_take_no_square_of_their_time() {
        constexpr int few = 500;
        constexpr int times_more = 8;
        constexpr double most_times_longer = 3.5 * times_more;
        const auto seconds_for = [](int count) {
            DriveContents before;
            before.entries.push_back({.folder = true});
            Incoming incoming;
            std::vector<int> songs;
            for (int song = 1; song <= count; ++song) {
                before.entries.push_back({.name = std::to_string(song) + ".flac",
                                          .size = size_on_drive + static_cast<std::uintmax_t>(song),
                                          .modified = time_of_top + song * time_later,
                                          .parent = top_entry});
                before.entries.front().children.push_back(song);
                incoming.entries.push_back(file(u"new %1.mp3"_s.arg(song)));
                songs.push_back(song);
            }
            Arrangement list(before);
            const std::clock_t start = std::clock();
            list.apply(list.convert(songs, AudioFormat::mp3).change);
            list.apply(list.number(top_entry, Numbering::add).change);
            list.apply(list.add(incoming, top_entry, list.count_duplicates(incoming, top_entry), DuplicatePolicy::leave_out));
            const Arrangement kept = list.rebased(before);
            const std::clock_t end = std::clock();
            return std::pair(static_cast<double>(end - start) / CLOCKS_PER_SEC, text(kept) == text(list));
        };
        const auto [short_time, few_kept] = seconds_for(few);
        const auto [long_time, many_kept] = seconds_for(few * times_more);
        QVERIFY(few_kept);
        QVERIFY(many_kept);
        QVERIFY2(long_time < short_time * most_times_longer, qPrintable(u"%1 s, then %2 s"_s.arg(short_time).arg(long_time)));
    }

    void a_new_converted_song_on_the_drive_is_the_one_copied() {
        Arrangement list(drive({u"a.mp3"_s}));
        list.apply(list.add(Incoming{{file(u"new.flac"_s)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        list.apply(list.convert({find(list, u"new.flac"_s)}, AudioFormat::mp3).change);
        // Copied already: another size, the source's time.
        DriveContents fresh = drive({u"a.mp3"_s, u"new.mp3"_s});
        fresh.entries.at(2).modified = time_of_new;
        const Arrangement kept = list.rebased(fresh);
        QCOMPARE(text(kept), u"a.mp3 new.mp3"_s);
        QVERIFY(!kept.differs_from_drive());
        // Not copied yet: still to come, still to be converted.
        const Arrangement again = list.rebased(drive({u"a.mp3"_s}));
        QCOMPARE(again.conversion(find(again, u"new.mp3"_s)), AudioFormat::mp3);
    }

    // Those that exFAT may not give have to be free beside whatever takes a cluster, and only then.
    void only_what_takes_a_cluster_needs_the_ones_not_found() {
        constexpr std::uintmax_t taken = 10;
        constexpr std::uintmax_t not_found = 63;
        QCOMPARE(PlanRoom{.not_found = not_found}.lack(0), Lack::none);
        for (const auto& [room, lack] : {std::pair(PlanRoom{.beside_the_files = taken, .not_found = not_found}, Lack::for_the_order),
                                         std::pair(PlanRoom{.for_the_rescued = taken, .not_found = not_found}, Lack::for_the_rescued)}) {
            QCOMPARE(room.lack(taken + not_found - 1), lack);
            QCOMPARE(room.lack(taken + not_found), Lack::none);
        }
    }

    // A write takes the drive for what a reading lists, so files in a folder that cannot be listed must not go unseen.
    void a_folder_nobody_may_list_ends_the_reading() {
        if (geteuid() == 0) {
            QSKIP("a superuser lists every folder");
        }
        const QTemporaryDir root;
        QVERIFY(root.isValid());
        const std::filesystem::path top = root.path().toStdString();
        const std::filesystem::path locked = top / "lost+found";
        std::filesystem::create_directory(locked);
        // Both are made removable again whatever a check below does.
        const auto restore = qScopeGuard([&top, &locked] {
            std::filesystem::permissions(top, std::filesystem::perms::owner_all);
            std::filesystem::permissions(locked, std::filesystem::perms::owner_all);
        });
        std::filesystem::permissions(locked, std::filesystem::perms::none);
        QVERIFY_THROWS_EXCEPTION(std::exception, std::ignore = read_contents(top));
        // A reading that only tells what is there skips the folder and says so, but never the top one.
        QCOMPARE(read_contents(top, {}, true).unreadable_folders, 1);
        std::filesystem::permissions(top, std::filesystem::perms::none);
        QVERIFY_THROWS_EXCEPTION(std::exception, std::ignore = read_contents(top, {}, true));
    }
};

} // namespace

QTEST_MAIN(ArrangementTest)
#include "arrangement_test.moc"
