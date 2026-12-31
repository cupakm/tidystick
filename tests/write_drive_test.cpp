// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Run by write_on_images.py on a mounted image.
#include "write_drive.h"

#include "arrangement.h"
#include "audio_conversion.h"
#include "audio_tags.h"
#include "copy_folders.h"
#include "file_size_limit.h"
#include "files_to_copy.h"
#include "lstat_answer.h"
#include "leftover_copy.h"
#include "main_window.h"
#include "on_image.h"
#include "set_order.h"
#include "sort_folder.h"

#include <QProcess>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <array>
#include <format>
#include <fstream>
#include <functional>
#include <optional>
#include <map>
#include <random>
#include <ranges>
#include <set>
#include <span>
#include <string_view>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace Qt::StringLiterals;
using namespace tidystick;
namespace fs = std::filesystem;

// Clang's profile library, in a coverage build only, writes its counts at exit, which _exit skips.
extern "C" int __llvm_profile_write_file() __attribute__((weak)); // NOLINT(bugprone-reserved-identifier): the library's

namespace {

// A forked child ends here, so that a coverage build counts what it ran; not a child that is killed (survives_a_kill).
[[noreturn]] void leave_child(int status) {
    if (__llvm_profile_write_file != nullptr) {
        __llvm_profile_write_file();
    }
    _exit(status);
}

constexpr unsigned seed = 1;
// A folder a killed run left: no process has the number of the kernel's own limit (pid_max at most 4194304).
constexpr std::string_view killed_run_folder = "write-4194304-abcdef";
constexpr std::uintmax_t small = 10;
// Of TIDYSTK.TMP or a file, less than the 4096 bytes that are compared of a cluster.
constexpr std::size_t part_of_a_head = 2000;
constexpr std::time_t start_of_1980 = 315532800;
constexpr std::uintmax_t smaller = 5;
constexpr std::uintmax_t grown = 7;
constexpr std::uintmax_t one_byte = 1;
// FAT's and exFAT's, in characters.
constexpr std::size_t longest_name = 255;
// The deletion after which a stop is asked for, and how many last rounds of the random run delete:
// round >= rounds - rounds_with_deletions is the last two.
constexpr int stop_at_deletion = 2;
constexpr int rounds_with_deletions = 2;
constexpr std::uintmax_t four_gigabytes = std::uintmax_t{1} << 32U;
constexpr std::uintmax_t megabyte = std::uintmax_t{1} << 20U;
// write_on_images.py runs the plug-pass tests on images whose volume label sits between the files, under this
// name: the first pass of a sort then leaves a hole and the plug pass runs. images.py holds the same two values
// for the Python side; the slot's size, SLOT_BYTES there, is slot_bytes below.
const std::string label_between_the_files = "TIDYTESTL";
// The slot that image's label is moved to; the short files fill the slots before it and these behind it, so that
// the label lies between them.
constexpr std::size_t label_slot = 5;
constexpr std::size_t shorts_behind_the_label = 6;
// A name of five directory slots on FAT, too long for the hole before the label.
const std::string long_name = "Lxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx.mp3";
// most_plugs in set_order.cpp: the plug pass's allowance, in clusters and in 8.3 slots.
constexpr std::uintmax_t plug_allowance = 100;
// The clusters left beside what setting the order takes, so that the first pass runs but the plug pass is refused.
constexpr std::uintmax_t clusters_for_the_first_pass = 16;
// FAT: one directory slot is 32 bytes.
constexpr std::uintmax_t slot_bytes = 32;

const auto no_report = [](const WriteProgress&) {};

// What the write did to the drive, in the order it did it; a report marks where a phase's work begins.
enum class Change : std::uint8_t { fsync, syncfs, rename, unlink, mkdir, rmdir, report };

struct Call {
    Change change;
    // Of a rename, where from.
    fs::path path;
    fs::path to = {};
    // Of a file synced, its size at that moment.
    std::uintmax_t size = 0;
    WritePhase phase = WritePhase::checking;
    // How many removed files and folders were held open at an fsync: their clusters are not free yet.
    int held = 0;
};

// Set while a test records the flushes and changes of the drive (the __wrap_ functions at the end of this file).
std::vector<Call>*& recorded_calls() {
    static std::vector<Call>* calls = nullptr;
    return calls;
}

// While set, the error that reading from a file of that path or removing a folder of it ends with; 0 for none.
std::function<int(const fs::path&)>& error_of_pread() {
    static std::function<int(const fs::path&)> answer;
    return answer;
}

std::function<int(const fs::path&)>& error_of_rmdir() {
    static std::function<int(const fs::path&)> answer;
    return answer;
}

// While set, the error that a flush of that path ends with, an fsync, a syncfs or the close of a file that was written; 0
// for none.
std::function<int(std::string_view call, const fs::path&)>& error_of_flush() {
    static std::function<int(std::string_view call, const fs::path&)> answer;
    return answer;
}

// The same for a rename.
std::function<int(const fs::path& from, const fs::path& to)>& error_of_rename() {
    static std::function<int(const fs::path& from, const fs::path& to)> answer;
    return answer;
}

// While set, whether the drive of that path says that it is read-only, as Linux makes one after a fault it finds on it.
std::function<bool(const fs::path&)>& read_only_to_statvfs() {
    static std::function<bool(const fs::path&)> answer;
    return answer;
}

// While set, how many seconds before now a file of that path says it was made; 0 for what the drive says.
std::function<std::int64_t(const fs::path&)>& made_earlier() {
    static std::function<std::int64_t(const fs::path&)> seconds;
    return seconds;
}

// While set, run before every syncfs: what the drive holds then is what a pull right after leaves of it.
std::function<void()>& before_syncfs() {
    static std::function<void()> action;
    return action;
}

// While set, how many changes of the drive are left before the process kills itself: before the one that brings it to 0.
std::optional<int>& changes_before_the_kill() {
    static std::optional<int> left;
    return left;
}

void count_a_change() {
    std::optional<int>& left = changes_before_the_kill();
    if (left && --*left == 0) {
        static_cast<void>(raise(SIGKILL));
    }
}

// Bytes of its own for every name: files that swapped places, or were cut or mixed up, do not compare equal.
std::string bytes_of(const std::string& name, std::uintmax_t size) {
    std::seed_seq seeds(name.begin(), name.end());
    std::mt19937 random(seeds);
    std::string bytes(size, '\0');
    std::ranges::generate(bytes, [&random] { return static_cast<char>(random()); });
    return bytes;
}

// Every file under the folder by its path from it, with its content: what an interrupted write left shows too.
std::map<std::string, std::string> files_on(const fs::path& folder) {
    std::map<std::string, std::string> files;
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(folder)) {
        if (entry.is_regular_file()) {
            files.emplace(entry.path().lexically_relative(folder).string(), on_image::read_file(entry.path()));
        }
    }
    return files;
}

// Run once after the next rename, as another program that changes the drive meanwhile.
std::function<void()>& after_next_rename() {
    static std::function<void()> action;
    return action;
}

// While set, what the disk of the converted songs says it has free (__wrap_statvfs at the end of this file).
std::optional<std::uintmax_t>& free_on_this_computer() {
    static std::optional<std::uintmax_t> bytes;
    return bytes;
}

// Run once before the length of a song is next read from its sound (held_read_sound_length at the end of this file).
std::function<void()>& before_next_sound_length() {
    static std::function<void()> action;
    return action;
}

// Those of this process's open files and folders that are removed, by the paths they had.
std::vector<fs::path> removed_and_held() {
    constexpr std::string_view removed = " (deleted)";
    std::vector<fs::path> held;
    for (const fs::directory_entry& open : fs::directory_iterator("/proc/self/fd")) {
        std::error_code unknown;
        const std::string path = fs::read_symlink(open.path(), unknown).string();
        if (path.ends_with(removed)) {
            held.emplace_back(path.substr(0, path.size() - removed.size()));
        }
    }
    return held;
}

class WriteDriveTest : public QObject {
    Q_OBJECT

public:
    explicit WriteDriveTest(fs::path root) : m_root(std::move(root)) {
        // The converted songs wait in a cache of the test's own.
        qputenv("XDG_CACHE_HOME", QFile::encodeName(m_cache.path()));
    }

private:
    static auto first_to_the_end(const Arrangement& list) {
        const std::vector<int>& names = list.children(top_entry);
        return list.move({names.front()}, top_entry, static_cast<int>(names.size())).change;
    }

private slots:
    void init() { on_image::clear(m_root); }

    void copies_into_the_wanted_order() {
        make({"b", "a", "d/", "d/y", "d/x"});
        Arrangement list = read();
        list.apply(list.sort(top_entry, SortKey::name));
        list.apply(list.add(Incoming{{source("new", 3 * megabyte + smaller), folder("n"), source("z", small, 1), source("y", 0, 1),
                                      folder("in", 1), source("deep", smaller, 4)},
                                     {}},
                            top_entry, 1, DuplicatePolicy::leave_out));
        list.apply(list.add(Incoming{{source("w?", small)}, {}}, 3, 1, DuplicatePolicy::leave_out));
        constexpr std::uintmax_t total = 3 * megabyte + 2 * smaller + 2 * small;
        std::uintmax_t last_bytes = 0;
        const auto counts = write_drive(
            m_root, list.seen(), list.plan(),
            [&last_bytes](const WriteProgress& progress) {
                last_bytes = std::max(last_bytes, progress.bytes_done);
                QCOMPARE(progress.bytes_total, progress.phase == WritePhase::checking ? 0 : total);
            },
            {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(counts->files_copied, 5);
        QCOMPARE(last_bytes, total);
        QCOMPARE(on_image::listed(m_root), u"a new n(z y in(deep)) b d(x w_ y)"_s);
        QCOMPARE(on_image::read_file(m_root / "new"), on_image::read_file(m_sources.filePath(u"new"_s).toStdString()));
        QCOMPARE(fs::file_size(m_root / "n/y"), std::uintmax_t{0});
        const auto age = fs::last_write_time(m_root / "new") -
                         fs::last_write_time(m_sources.filePath(u"new"_s).toStdString());
        constexpr std::chrono::seconds time_step_of_fat{2};
        QVERIFY(std::chrono::abs(age) <= time_step_of_fat);
        // Nothing left to do.
        QCOMPARE(on_image::listed(m_root), listed(list, top_entry));
        QVERIFY(!read_contents(m_root).unfinished);
    }

    void moves_between_folders_that_hold_each_other_s_names() {
        make({"x/", "x/a", "y/", "y/a", "z/", "z/a", "A/", "A/B/", "A/B/c", "A/k"});
        Arrangement list = read();
        fs::resize_file(m_root / "x/a", 1);
        fs::resize_file(m_root / "y/a", 2);
        fs::resize_file(m_root / "z/a", 3);
        list = read();
        DrivePlan plan = list.plan();
        // Round: x/a to y, y/a to z, z/a to x; and B out of A, A into B.
        const auto at = [&list](const char* path) {
            for (std::size_t entry = 0; entry < list.seen().entries.size(); ++entry) {
                if (path_of(list.seen(), static_cast<int>(entry)) == path) {
                    return static_cast<int>(entry);
                }
            }
            return no_entry;
        };
        const auto put = [&plan](int entry, int into) {
            std::erase(plan[static_cast<std::size_t>(plan[static_cast<std::size_t>(entry)].parent)].children, entry);
            plan[static_cast<std::size_t>(entry)].parent = into;
            plan[static_cast<std::size_t>(into)].children.push_back(entry);
        };
        put(at("x/a"), at("y"));
        put(at("y/a"), at("z"));
        put(at("z/a"), at("x"));
        put(at("A/B"), top_entry);
        put(at("A"), at("A/B"));
        const auto counts = write_drive(m_root, list.seen(), plan, no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(on_image::listed(m_root), u"x(a) y(a) z(a) B(c A(k))"_s);
        QCOMPARE(fs::file_size(m_root / "y/a"), std::uintmax_t{1});
        QCOMPARE(fs::file_size(m_root / "z/a"), std::uintmax_t{2});
        QCOMPARE(fs::file_size(m_root / "x/a"), std::uintmax_t{3});
    }

    void gives_new_names() {
        make({"one", "two", "d/"});
        const Arrangement list = read();
        DrivePlan plan = list.plan();
        plan[1].name = "two";
        plan[2].name = "ONE";
        plan[3].name = "D";
        fs::resize_file(m_root / "one", smaller);
        QCOMPARE(failed(write_drive(m_root, list.seen(), plan, no_report, {})).kind, ErrorKind::changed);
        const DriveContents seen = read_contents(m_root);
        QVERIFY(write_drive(m_root, seen, plan, no_report, {}));
        QCOMPARE(on_image::listed(m_root), u"two ONE D()"_s);
        QCOMPARE(fs::file_size(m_root / "two"), smaller);
    }

    void deletes_what_was_marked_and_nothing_else() {
        make({"a", "b", "d/", "d/x", "d/y", "e", "f/", "f/g"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"d"_s), find(list, u"f"_s), find(list, u"b"_s)}));
        QVERIFY(list.differs_from_drive());
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(counts->entries_deleted, 6);
        QCOMPARE(on_image::listed(m_root), u"a e"_s);
        QCOMPARE(on_image::listed(m_root), listed(list, top_entry));
        QVERIFY(!read_contents(m_root).unfinished);
    }

    // Another drive is mounted on a folder in a mount namespace of a child of its own, so that no one else sees it.
    void names_a_folder_to_delete_that_another_drive_is_in() {
        make({"a", "p/", "p/m/"});
        run_beside_other_drives({"p/m"}, [this](const Arrangement& list) {
            const int folder = find(list, u"p"_s);
            const int inner = find(list, u"m"_s);
            if (folder == no_entry || inner == no_entry) {
                return Outcome::not_listed;
            }
            if (!list.seen().entries[static_cast<std::size_t>(list.entry(inner).on_drive)].other_drive) {
                return Outcome::not_flagged;
            }
            if (!list.delete_entries({folder}).empty()) {
                return Outcome::marked;
            }
            // As a list from before the mount would ask.
            DrivePlan plan = list.write_plan();
            plan[static_cast<std::size_t>(folder)].deleted = true;
            plan[static_cast<std::size_t>(inner)].deleted = true;
            std::erase(plan[top_entry].children, folder);
            return refused_as(list, plan, {ErrorKind::drive_inside, "p/m"});
        });
        if (QTest::currentTestResolved()) {
            return;
        }
        QCOMPARE(on_image::listed(m_root), u"a p(m())"_s);
    }

    void keeps_a_folder_that_another_drive_is_in_as_and_where_it_is() {
        make({"p/", "p/f", "p/m/", "q/"});
        const Error refusal{ErrorKind::drive_inside_stays, "p/m"};
        run_beside_other_drives({"p/m"}, [this, &refusal](const Arrangement& list) {
            if (find(list, u"m"_s) == no_entry || find(list, u"p"_s) == no_entry || find(list, u"q"_s) == no_entry) {
                return Outcome::not_listed;
            }
            DrivePlan renamed = list.plan();
            renamed[static_cast<std::size_t>(find(list, u"m"_s))].name = "n";
            DrivePlan reordered = list.plan();
            std::ranges::reverse(reordered[static_cast<std::size_t>(find(list, u"p"_s))].children);
            Arrangement moved = list;
            moved.apply(moved.move({find(list, u"m"_s)}, find(list, u"q"_s), 0).change);
            for (const DrivePlan& plan : {renamed, reordered, moved.write_plan()}) {
                if (const Outcome outcome = refused_as(list, plan, refusal); outcome != Outcome::as_wanted) {
                    return outcome;
                }
            }
            return Outcome::as_wanted;
        });
        if (QTest::currentTestResolved()) {
            return;
        }
        QCOMPARE(on_image::listed(m_root), u"p(f m()) q()"_s);
    }

    // Nothing comes into the folder another drive is mounted on: the copy there would cross drives and fail halfway,
    // after the moves and first deletions ran.
    void refuses_what_comes_into_a_folder_that_another_drive_is_in() {
        make({"a", "p/", "p/m/"});
        run_beside_other_drives({"p/m"}, [this](const Arrangement& list) {
            const int m = find(list, u"m"_s);
            const int a = find(list, u"a"_s);
            if (m == no_entry || a == no_entry) {
                return Outcome::not_listed;
            }
            const Error refusal{ErrorKind::drive_inside_stays, "p/m"};
            // A new file into the mount folder.
            DrivePlan added = list.write_plan();
            const int fresh = static_cast<int>(added.size());
            added.push_back({.name = "new",
                             .folder = false,
                             .on_drive = no_entry,
                             .source = sparse("new", small).path,
                             .parent = m});
            added[static_cast<std::size_t>(m)].children.push_back(fresh);
            // An existing file moved into it.
            DrivePlan moved = list.write_plan();
            std::erase(moved[top_entry].children, a);
            moved[static_cast<std::size_t>(a)].parent = m;
            moved[static_cast<std::size_t>(m)].children.push_back(a);
            for (const DrivePlan& plan : {added, moved}) {
                if (const Outcome outcome = refused_as(list, plan, refusal); outcome != Outcome::as_wanted) {
                    return outcome;
                }
            }
            return Outcome::as_wanted;
        });
        if (QTest::currentTestResolved()) {
            return;
        }
        QCOMPARE(on_image::listed(m_root), u"a p(m())"_s);
    }

    // The folders it is in may move: only the entry the drive is mounted on cannot be renamed.
    void moves_the_folder_that_holds_another_drive() {
        make({"p/", "p/m/", "q/"});
        run_beside_other_drives({"p/m"}, [this](const Arrangement& list) {
            if (find(list, u"p"_s) == no_entry || find(list, u"q"_s) == no_entry) {
                return Outcome::not_listed;
            }
            Arrangement moved = list;
            moved.apply(moved.move({find(list, u"p"_s)}, find(list, u"q"_s), 0).change);
            if (!write_drive(m_root, list.seen(), moved.write_plan(), no_report, {})) {
                return Outcome::other_error;
            }
            return device_of(m_root / "q/p/m") != device_of(m_root) ? Outcome::as_wanted : Outcome::mount_left_behind;
        });
        if (QTest::currentTestResolved()) {
            return;
        }
        QCOMPARE(on_image::listed(m_root), u"q(p(m()))"_s);
    }

    void names_a_file_to_delete_that_another_drive_is_on() {
        make({"p/", "p/f", "g"});
        const fs::path elsewhere = m_sources.filePath(u"elsewhere"_s).toStdString();
        on_image::make_file(elsewhere, one_byte);
        run_beside_other_drives({"p/f"}, [this](const Arrangement& list) {
            const int file = find(list, u"f"_s);
            if (file == no_entry) {
                return Outcome::not_listed;
            }
            if (!list.seen().entries[static_cast<std::size_t>(list.entry(file).on_drive)].other_drive) {
                return Outcome::not_flagged;
            }
            if (!list.delete_entries({file}).empty()) {
                return Outcome::marked;
            }
            DrivePlan plan = list.write_plan();
            plan[static_cast<std::size_t>(file)].deleted = true;
            std::erase(plan[static_cast<std::size_t>(find(list, u"p"_s))].children, file);
            return refused_as(list, plan, {ErrorKind::drive_inside, "p/f"});
        }, elsewhere);
        if (QTest::currentTestResolved()) {
            return;
        }
        QCOMPARE(on_image::listed(m_root), u"p(f) g"_s);
    }

    void deletes_while_the_rest_changes_places() {
        make({"a", "b", "c", "d/", "d/x", "d/y", "e/"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"b"_s), find(list, u"x"_s)}));
        list.apply(list.move({find(list, u"y"_s)}, top_entry, 0).change);
        list.apply(list.sort(top_entry, SortKey::name));
        list.apply(list.rename(find(list, u"c"_s), u"z"_s));
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(on_image::listed(m_root), u"a z d() e() y"_s);
    }

    void a_file_moved_out_of_a_deleted_folder_stays() {
        make({"d/", "d/keep", "d/gone", "d/in/", "d/in/gone", "x/"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"d"_s)}));
        // Marked with the folder, and taken from it: the move is the later wish.
        list.apply(list.sort(top_entry, SortKey::name));
        QCOMPARE(list.move({find(list, u"keep"_s)}, find(list, u"x"_s), 0).change.empty(), true);
        DrivePlan plan = list.write_plan();
        const std::size_t keep = static_cast<std::size_t>(find(list, u"keep"_s));
        plan[keep].deleted = false;
        plan[keep].parent = find(list, u"x"_s);
        plan[static_cast<std::size_t>(find(list, u"x"_s))].children.push_back(static_cast<int>(keep));
        const auto counts = write_drive(m_root, list.seen(), plan, no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(counts->entries_deleted, 4);
        QCOMPARE(on_image::listed(m_root), u"x(keep)"_s);
    }

    // ---- Conversions ----

    void converts_a_song_of_the_drive_in_its_place() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        make({"x"});
        fs::copy_file(audio("song.flac"), m_root / "a.flac");
        on_image::make_file(m_root / "z", small);
        Arrangement list = read();
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::mp3).change);
        std::vector<WritePhase> phases;
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), [&phases](const WriteProgress& progress) {
            if (phases.empty() || phases.back() != progress.phase) {
                phases.push_back(progress.phase);
            }
        }, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(counts->songs_converted, 1);
        QCOMPARE(counts->files_copied, 1);
        QCOMPARE(counts->entries_deleted, 1);
        QVERIFY(counts->not_converted.empty());
        // The converted song is whole on the drive before its original goes, in its place in the order.
        QVERIFY(std::ranges::find(phases, WritePhase::copying) < std::ranges::find(phases, WritePhase::deleting));
        QCOMPARE(phases.at(1), WritePhase::converting);
        QCOMPARE(on_image::listed(m_root), u"x a.mp3 z"_s);
        QCOMPARE(read_audio_tags(m_root / "a.mp3")->format, AudioFormat::mp3);
        QVERIFY(!fs::exists(conversion_cache()));
    }

    // Marked before the list had read what they hold: a song that is in the format already is written as it is. FLAC in an Ogg
    // file is not the FLAC file that its new name says, nor a bare AAC stream an .m4a.
    void a_song_in_the_format_already_is_not_converted() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        make({"x"});
        fs::copy_file(audio("song.m4a"), m_root / "a.m4a");
        fs::copy_file(audio("song.oga"), m_root / "b.oga");
        fs::copy_file(audio("song.aac"), m_root / "c.mp3");
        Arrangement list = read();
        list.apply(list.add(Incoming{{real_source("song.m4a")}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        list.apply(list.convert({find(list, u"a.m4a"_s), find(list, u"c.mp3"_s), find(list, u"song.m4a"_s)}, AudioFormat::aac).change);
        list.apply(list.convert({find(list, u"b.oga"_s)}, AudioFormat::flac).change);
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(on_image::listed(m_root), u"x a.m4a b.flac c.m4a song.m4a"_s);
        for (const char* const name : {"a.m4a", "song.m4a"}) {
            QVERIFY(on_image::read_file(m_root / name) == on_image::read_file(audio("song.m4a")));
        }
        QVERIFY(!read_audio_tags(m_root / "b.flac")->in_ogg);
        QCOMPARE(counts->converted_already, (std::map<AudioFormat, int>{{AudioFormat::aac, 2}}));
        constexpr std::streamoff type_at = 4;
        QCOMPARE(on_image::read_file(m_root / "c.m4a").substr(type_at, 4), std::string("ftyp"));
        QCOMPARE(counts->songs_converted, 2);
        QCOMPARE(counts->entries_deleted, 2);
        QVERIFY(counts->not_converted.empty());
    }

    void converts_a_new_song_on_its_way_and_leaves_the_computer_s_file() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        make({"a"});
        Arrangement list = read();
        const IncomingEntry song = real_source("song.ogg");
        const auto size = fs::file_size(song.path);
        const auto time = fs::last_write_time(song.path);
        list.apply(list.add(Incoming{{song}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        list.apply(list.convert({find(list, u"song.ogg"_s)}, AudioFormat::flac).change);
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(on_image::listed(m_root), u"a song.flac"_s);
        QCOMPARE(read_audio_tags(m_root / "song.flac")->format, AudioFormat::flac);
        QCOMPARE(fs::file_size(song.path), size);
        QCOMPARE(fs::last_write_time(song.path), time);
        // The copy has the song's time, as FAT keeps it.
        constexpr auto fat_time_step = std::chrono::seconds(2);
        QVERIFY(std::chrono::abs(fs::last_write_time(m_root / "song.flac") - time) <= fat_time_step);
        QVERIFY(!fs::exists(conversion_cache()));
    }

    void a_song_that_cannot_be_converted_is_left_out_and_the_rest_written() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        make({"a"});
        std::ofstream(m_root / "bad.flac") << "no song";
        fs::copy_file(audio("song.wav"), m_root / "good.wav");
        Arrangement list = read();
        IncomingEntry junk = source("junk.wav", small);
        list.apply(list.add(Incoming{{junk}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        list.apply(list.convert({find(list, u"bad.flac"_s), find(list, u"good.wav"_s), find(list, u"junk.wav"_s)},
                                AudioFormat::mp3)
                       .change);
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(counts->not_converted, (std::vector<std::string>{"bad.flac", "junk.wav"}));
        QCOMPARE(counts->songs_converted, 1);
        QCOMPARE(on_image::listed(m_root), u"a bad.flac good.mp3"_s);
    }

    // ffmpeg converts what it finds of a damaged song and ends with success: the song itself stays, byte for byte.
    void a_damaged_song_that_still_opens_keeps_its_original() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        make({"a"});
        std::ostringstream whole;
        whole << std::ifstream(audio("tone.flac"), std::ios::binary).rdbuf();
        std::string bytes = whole.str();
        // A bad place of a drive, read as zeros.
        const std::size_t start = bytes.size() / 4;
        bytes.replace(start, start, start, '\0');
        std::ofstream(m_root / "damaged.flac", std::ios::binary) << bytes;
        Arrangement list = read();
        list.apply(list.convert({find(list, u"damaged.flac"_s)}, AudioFormat::mp3).change);
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(counts->not_converted, std::vector<std::string>{"damaged.flac"});
        QCOMPARE(counts->songs_converted, 0);
        QCOMPARE(counts->entries_deleted, 0);
        QCOMPARE(on_image::listed(m_root), u"a damaged.flac"_s);
        std::ostringstream left;
        left << std::ifstream(m_root / "damaged.flac", std::ios::binary).rdbuf();
        QVERIFY(left.str() == bytes);
    }

    // A write that was cut off left songs in the work folders, one of them under a name that is taken: each is converted
    // from where it lies.
    void songs_an_interrupted_write_left_are_converted() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        make({"b.flac", "d/"});
        const fs::path work = m_root / first_work_folder;
        fs::create_directories(work / "e");
        fs::create_directories(m_root / "d" / first_work_folder);
        fs::copy_file(audio("song.flac"), work / "a.flac");
        fs::copy_file(audio("song.flac"), work / "b.flac");
        fs::copy_file(audio("song.flac"), work / "e" / "in.flac");
        fs::copy_file(audio("song.flac"), m_root / "d" / first_work_folder / "deep.flac");
        Arrangement list = read();
        std::vector<int> songs;
        for (const QString& name : {u"a.flac"_s, u"b (2).flac"_s, u"in.flac"_s, u"deep.flac"_s}) {
            songs.push_back(find(list, name));
            QVERIFY(songs.back() != no_entry);
            QVERIFY2(fs::is_regular_file(list.readable_path(songs.back(), m_root)), qPrintable(name));
        }
        list.apply(list.convert(songs, AudioFormat::mp3).change);
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QVERIFY(counts->not_converted.empty());
        QCOMPARE(counts->songs_converted, 4);
        QCOMPARE(on_image::listed(m_root), u"b.flac d(deep.mp3) e(in.mp3) a.mp3 b (2).mp3"_s);
        QCOMPARE(read_audio_tags(m_root / "e" / "in.mp3")->format, AudioFormat::mp3);
    }

    // The computer's trouble is no fault of the song or the drive: the write is refused with nothing changed.
    void a_trouble_of_the_computer_refuses_the_write_data() {
        QTest::addColumn<QString>("trouble");
        QTest::addColumn<ErrorKind>("kind");
        QTest::newRow("the disk has too little room") << u"room"_s << ErrorKind::computer_full;
        QTest::newRow("the disk runs full on the way") << u"full"_s << ErrorKind::computer_full;
        QTest::newRow("the cache cannot be made") << u"locked"_s << ErrorKind::computer_folder;
        QTest::newRow("the cache goes on the way") << u"gone"_s << ErrorKind::computer_folder;
    }

    void a_trouble_of_the_computer_refuses_the_write() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        QFETCH(const QString, trouble);
        QFETCH(const ErrorKind, kind);
        make({"x", "gone"});
        fs::copy_file(audio("tone.flac"), m_root / "a.flac");
        const QString before = on_image::listed(m_root);
        Arrangement list = read();
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::wav).change);
        list.apply(list.delete_entries({find(list, u"gone"_s)}));
        list.apply(list.add(Incoming{{source("new", small)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        const QByteArray cache = qgetenv("XDG_CACHE_HOME");
        const fs::path locked = m_sources.filePath(u"locked"_s).toStdString();
        std::optional<FileSizeLimit> limit;
        if (trouble == u"room"_s) {
            free_on_this_computer() = megabyte;
        } else if (trouble == u"full"_s) {
            limit.emplace(megabyte);
        } else if (trouble == u"locked"_s) {
            fs::create_directories(locked);
            fs::permissions(locked, fs::perms::owner_read | fs::perms::owner_exec);
            qputenv("XDG_CACHE_HOME", QByteArray::fromStdString(locked.string()));
        }
        bool converting = false;
        const auto result = write_drive(m_root, list.seen(), list.write_plan(), [&](const WriteProgress& progress) {
            converting = converting || progress.phase == WritePhase::converting;
            if (trouble == u"gone"_s && progress.phase == WritePhase::converting) {
                fs::remove_all(conversion_cache());
            }
        }, {});
        limit.reset();
        free_on_this_computer().reset();
        qputenv("XDG_CACHE_HOME", cache);
        if (fs::exists(locked)) {
            fs::permissions(locked, fs::perms::owner_all);
            fs::remove(locked);
        }
        QCOMPARE(failed(result).kind, kind);
        // Told before the long part where it can be.
        QCOMPARE(converting, trouble == u"full"_s || trouble == u"gone"_s);
        QCOMPARE(on_image::listed(m_root), before);
        QVERIFY(!fs::exists(conversion_cache()));
        // The marks go on: with the trouble over, the same plan is written.
        QVERIFY(write_drive(m_root, list.seen(), list.write_plan(), no_report, {}));
        QCOMPARE(on_image::listed(m_root), u"x a.wav new"_s);
    }

    // A length that is wrong, as a damaged song states it or as TagLib takes it from an MP3's first frame, is no reason to
    // refuse the write for the room of the computer.
    void a_wrong_length_does_not_refuse_the_write_data() {
        QTest::addColumn<bool>("damaged");
        QTest::addColumn<std::uintmax_t>("free");
        // The first far above what a file of its size can hold, the second between the WAV and what the first frames promise.
        constexpr std::uintmax_t plenty = 100 * megabyte;
        constexpr std::uintmax_t enough = 3 * megabyte;
        QTest::newRow("a damaged FLAC that states weeks") << true << plenty;
        QTest::newRow("a sound MP3 whose first frames are small") << false << enough;
    }

    void a_wrong_length_does_not_refuse_the_write() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        QFETCH(const bool, damaged);
        QFETCH(const std::uintmax_t, free);
        const fs::path song = m_root / (damaged ? "a.flac" : "a.mp3");
        if (damaged) {
            fs::copy_file(audio("tone.flac"), song);
            // The number of samples: the last 36 bits before the checksum in the first block (RFC 9639, 8.2).
            constexpr std::streamoff samples_at = 22;
            constexpr std::size_t samples_bytes = 4;
            std::fstream file(song, std::ios::binary | std::ios::in | std::ios::out);
            file.seekp(samples_at);
            file << std::string(samples_bytes, '\xff');
        } else {
            // A second of silence, then noise, at a variable rate and without the header that would tell the length.
            QProcess ffmpeg;
            ffmpeg.start(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s, u"-i"_s,
                                       u"anoisesrc=r=44100:d=21,volume=enable='lt(t,1)':volume=0"_s, u"-q:a"_s, u"0"_s,
                                       u"-write_xing"_s, u"0"_s, QString::fromStdString(song.string())});
            ffmpeg.waitForFinished();
        }
        Arrangement list = read();
        list.apply(list.convert({find(list, QString::fromStdString(song.filename().string()))}, AudioFormat::wav).change);
        const std::uintmax_t stated = estimated_size({AudioFormat::wav, {}}, read_audio_tags(song).value(), 0);
        QVERIFY2(stated > free, qPrintable(QString::number(stated)));
        list.set_tags(list.children(top_entry).front(), read_audio_tags(song));
        // A song's size bounds what the window takes for its length as well.
        const QString said = text_of_the_space(list);
        QVERIFY2(!damaged || said.contains(u"free after writing"_s), qPrintable(said));
        free_on_this_computer() = free;
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        free_on_this_computer().reset();
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(counts->songs_converted, damaged ? 0 : 1);
        QCOMPARE(counts->not_converted.size(), damaged ? std::size_t{1} : std::size_t{0});
    }

    // Before the write is refused for the room of the computer, songs are read to their end, which can take long.
    void a_stop_ends_the_counting_of_a_length() {
        make({"x"});
        fs::copy_file(audio("vbr.mp3"), m_root / "a.mp3");
        Arrangement list = read();
        list.apply(list.convert({find(list, u"a.mp3"_s)}, AudioFormat::wav).change);
        std::stop_source stop;
        bool counted = false;
        free_on_this_computer() = 0;
        before_next_sound_length() = [&] {
            counted = true;
            stop.request_stop();
        };
        const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, stop.get_token());
        free_on_this_computer().reset();
        before_next_sound_length() = {};
        QVERIFY(counted);
        QCOMPARE(failed(result).kind, ErrorKind::cancelled);
        QCOMPARE(on_image::listed(m_root), u"x a.mp3"_s);
    }

    // Refused by name before anything is converted, as one that is only copied is.
    void a_new_song_to_convert_that_is_gone_is_refused() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        make({"x"});
        Arrangement list = read();
        const IncomingEntry gone = real_source("song.flac");
        const IncomingEntry copied = source("copied", small);
        list.apply(list.add(Incoming{{gone, real_source("song.wav"), copied}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        list.apply(list.convert({find(list, u"song.flac"_s), find(list, u"song.wav"_s)}, AudioFormat::mp3).change);
        const auto refuse = [&](const fs::path& missing, const WritePhase gone_from) {
            bool converting = false;
            const fs::path away = missing.string() + ".away";
            fs::rename(missing, away);
            if (gone_from == WritePhase::converting) {
                fs::rename(away, missing);
            }
            const auto result = write_drive(m_root, list.seen(), list.write_plan(), [&](const WriteProgress& progress) {
                if (progress.phase == WritePhase::converting && !std::exchange(converting, true) &&
                    gone_from == WritePhase::converting) {
                    fs::rename(missing, away);
                }
            }, {});
            fs::rename(away, missing);
            QCOMPARE(failed(result), (Error{ErrorKind::source_unreadable, missing.filename().string()}));
            QCOMPARE(converting, gone_from == WritePhase::converting);
            QCOMPARE(on_image::listed(m_root), u"x"_s);
        };
        refuse(gone.path, WritePhase::checking);
        refuse(copied.path, WritePhase::checking);
        refuse(gone.path, WritePhase::converting);
    }

    // The name the conversion freed was taken by a new file: the song left out keeps a free one beside it. A typed name is
    // kept whole.
    void a_song_left_out_whose_name_was_taken_gets_a_free_one() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        // Without a song in them.
        make({"z", "a.flac", "b.flac", "c.flac", "d.flac"});
        Arrangement list = read();
        const auto convert = [&list](const QString& name) {
            const int song = find(list, name);
            list.apply(list.convert({song}, AudioFormat::mp3).change);
            return song;
        };
        convert(u"a.flac"_s);
        // Names typed after that: of the conversion they hold its ending alone, and none is put behind the song's own.
        list.apply(list.rename(convert(u"b.flac"_s), u"Live. A long title without an ending"_s));
        list.apply(list.rename(convert(u"c.flac"_s), u"Song Vol. 2"_s));
        list.apply(list.rename(convert(u"d.flac"_s), u"Own.flac"_s));
        list.apply(list.add(Incoming{{source("a.flac", small)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        QCOMPARE(listed(list, top_entry), u"z a.mp3 Live. A long title without an ending Song Vol. 2 Own.flac a.flac"_s);
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(counts->not_converted, (std::vector<std::string>{"a (2).flac", "Live. A long title without an ending.flac",
                                                                  "Song Vol. 2.flac", "Own.flac"}));
        QCOMPARE(on_image::listed(m_root), u"z a (2).flac Live. A long title without an ending.flac Song Vol. 2.flac Own.flac a.flac"_s);
        QCOMPARE(fs::file_size(m_root / "a.flac"), small);
    }

    // The same with a name as long as the drive holds: its stem is cut to make room for the number.
    void a_song_left_out_whose_long_name_was_taken_gets_a_shorter_one() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        const std::string ending = ".flac";
        const std::string number = " (2)";
        const std::string taken = std::string(longest_name - ending.size(), 'a') + ending;
        const std::string cut = std::string(longest_name - number.size() - ending.size(), 'a') + number + ending;
        std::ofstream(m_root / taken) << "no song";
        Arrangement list = read();
        list.apply(list.convert({find(list, QString::fromStdString(taken))}, AudioFormat::mp3).change);
        list.apply(list.add(Incoming{{source(taken, small)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(counts->not_converted, std::vector<std::string>{cut});
        QCOMPARE(fs::file_size(m_root / taken), small);
        QVERIFY(fs::exists(m_root / cut));
    }

    // Converting can take long: what another program changed on the drive meanwhile stops the write before it starts.
    void a_drive_changed_while_converting_is_refused() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        fs::copy_file(audio("song.flac"), m_root / "a.flac");
        make({"b"});
        Arrangement list = read();
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::mp3).change);
        bool changed = false;
        const auto result = write_drive(m_root, list.seen(), list.write_plan(), [this, &changed](const WriteProgress& progress) {
            if (progress.phase == WritePhase::converting && !changed) {
                on_image::make_file(m_root / "c", small);
                changed = true;
            }
        }, {});
        QCOMPARE(failed(result).kind, ErrorKind::changed);
        QCOMPARE(on_image::listed(m_root), u"a.flac b c"_s);
        QVERIFY(!fs::exists(conversion_cache()));
    }

    // What a killed run left in the cache goes at the next write, also one that converts nothing.
    void a_write_takes_what_a_killed_conversion_left() {
        make({"a"});
        const fs::path left = conversion_cache() / killed_run_folder;
        fs::create_directories(left);
        std::ofstream(left / "0.mp3") << "half";
        Arrangement list = read();
        list.apply(list.rename(find(list, u"a"_s), u"b"_s));
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QVERIFY(!fs::exists(conversion_cache()));
    }

    void a_stop_while_converting_changes_nothing() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        fs::copy_file(audio("song.flac"), m_root / "a.flac");
        make({"b"});
        Arrangement list = read();
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::mp3).change);
        list.apply(list.delete_entries({find(list, u"b"_s)}));
        std::stop_source stop;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&stop](const WriteProgress& progress) {
                if (progress.phase == WritePhase::converting) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        QCOMPARE(failed(result).kind, ErrorKind::cancelled);
        QCOMPARE(on_image::listed(m_root), u"a.flac b"_s);
        QVERIFY(!fs::exists(conversion_cache()));
    }

    void a_stop_after_the_converted_copy_goes_on_from_it() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        fs::copy_file(audio("song.flac"), m_root / "a.flac");
        Arrangement list = read();
        list.apply(list.convert({find(list, u"a.flac"_s)}, AudioFormat::mp3).change);
        list.apply(list.add(Incoming{{source("zz", 4 * megabyte)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        std::stop_source stop;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&stop](const WriteProgress& progress) {
                if (progress.phase == WritePhase::copying && progress.name == "zz" && progress.bytes_done > megabyte) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        QCOMPARE(failed(result).kind, ErrorKind::cancelled);
        // The original stays until its copy is whole and every file is copied.
        QVERIFY(fs::exists(m_root / "a.flac"));
        QVERIFY(fs::exists(m_root / "a.mp3"));
        const Arrangement kept = list.rebased(read_contents(m_root));
        QVERIFY(kept.is_deleted(find(kept, u"a.flac"_s)));
        QVERIFY(!kept.conversion(find(kept, u"a.mp3"_s)));
        QVERIFY(write_drive(m_root, kept.seen(), kept.write_plan(), no_report, {}));
        QCOMPARE(on_image::listed(m_root), u"a.mp3 zz"_s);
    }

    void the_space_check_counts_the_converted_sizes() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        constexpr int seconds = 10;
        constexpr int low_kilobits = 128;
        // Room for the MP3, not for the WAV it is made of.
        constexpr std::uintmax_t room = megabyte / 2;
        const IncomingEntry song = made_wav("long.wav", seconds);
        QVERIFY(song.size > 2 * room);
        struct statvfs system{};
        QCOMPARE(statvfs(m_root.c_str(), &system), 0);
        fill("full", room / system.f_frsize);
        Arrangement plain = read();
        plain.apply(plain.add(Incoming{{song}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        QCOMPARE(failed(write_drive(m_root, plain.seen(), plain.write_plan(), no_report, {})).kind,
                 ErrorKind::no_space_for_files);
        Arrangement converting = plain;
        converting.apply(converting.convert({find(converting, u"long.wav"_s)}, AudioFormat::mp3).change);
        ConversionSettings settings;
        settings.of(AudioFormat::mp3).kilobits = low_kilobits;
        const auto counts = write_drive(m_root, converting.seen(), converting.write_plan(settings), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(on_image::listed(m_root), u"full long.mp3"_s);
    }

    // The old file waits for the new one of its name.
    void replaces_a_file_by_a_new_one_of_its_name() {
        make({"a", "song", "z"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"song"_s)}));
        IncomingEntry replacement = source("song", 3 * megabyte);
        list.apply(list.add(Incoming{{replacement}, {}}, top_entry, 1, DuplicatePolicy::leave_out));
        QCOMPARE(listed(list, top_entry), u"a song z"_s);
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(counts->entries_deleted, 1);
        QCOMPARE(counts->files_copied, 1);
        QCOMPARE(on_image::listed(m_root), u"a song z"_s);
        QCOMPARE(fs::file_size(m_root / "song"), 3 * megabyte);
        QVERIFY(!read_contents(m_root).unfinished);
    }

    void a_folder_is_replaced_by_a_new_one_of_its_name() {
        make({"a", "d/", "d/old"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"d"_s)}));
        list.apply(list.add(Incoming{{folder("d"), source("new", small, 0)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(on_image::listed(m_root), u"d(new) a"_s);
    }

    // Nothing is deleted whose replacement is not on the drive whole.
    void keeps_the_old_file_while_the_new_one_is_not_copied() {
        make({"a", "song", "other"});
        Arrangement list = read();
        const std::uintmax_t old_size = fs::file_size(m_root / "song");
        list.apply(list.delete_entries({find(list, u"song"_s), find(list, u"other"_s)}));
        list.apply(list.add(Incoming{{source("song", 4 * megabyte)}, {}}, top_entry, 1, DuplicatePolicy::leave_out));
        std::stop_source stop;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&stop](const WriteProgress& progress) {
                if (progress.phase == WritePhase::copying && progress.bytes_done > 0) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        QCOMPARE(failed(result).kind, ErrorKind::cancelled);
        QCOMPARE(fs::file_size(m_root / "song"), old_size);
        QVERIFY(fs::exists(m_root / "a"));
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        // What had no replacement was deleted first, as marked.
        QVERIFY(!fs::exists(m_root / "other"));
        // The same wishes go on from there.
        const Arrangement kept = list.rebased(read_contents(m_root));
        QCOMPARE(files_to_copy(kept), 1);
        QVERIFY(kept.has_deletions());
        QVERIFY(write_drive(m_root, kept.seen(), kept.write_plan(), no_report, {}));
        QCOMPARE(fs::file_size(m_root / "song"), 4 * megabyte);
        QCOMPARE(on_image::listed(m_root), u"a song"_s);
    }

    void a_stop_after_a_replacement_leaves_no_second_copy_of_it() {
        make({"a", "song"});
        Arrangement list = read();
        const std::uintmax_t old_size = fs::file_size(m_root / "song");
        list.apply(list.delete_entries({find(list, u"song"_s)}));
        list.apply(list.add(Incoming{{source("song", megabyte), source("zz", 4 * megabyte)}, {}}, top_entry, 1,
                            DuplicatePolicy::leave_out));
        std::stop_source stop;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&stop](const WriteProgress& progress) {
                if (progress.phase == WritePhase::copying && progress.name == "zz" && progress.bytes_done > megabyte) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        QCOMPARE(failed(result).kind, ErrorKind::cancelled);
        QCOMPARE(fs::file_size(m_root / "song"), old_size);
        // The next reading shows what is there, and the wishes go on from it without a second "song".
        const Arrangement kept = list.rebased(read_contents(m_root));
        QCOMPARE(on_image::listed(m_root), u"a song"_s);
        QCOMPARE(files_to_copy(kept), 2);
        QVERIFY(write_drive(m_root, kept.seen(), kept.write_plan(), no_report, {}));
        QCOMPARE(fs::file_size(m_root / "song"), megabyte);
        QCOMPARE(on_image::listed(m_root), u"a song zz"_s);
    }

    // Of two equal files, or folders, one is deleted and the other takes its place, by a rename or a move. Stopped behind
    // that, the write that goes on does not take the one that stays for the deleted one.
    void a_stop_after_a_twin_took_a_deleted_place_keeps_it() {
        struct Case {
            std::vector<std::string> files;
            QString wanted;
            std::function<void(Arrangement&)> wish;
        };
        const auto rename_to = [](const QString& deleted, const QString& twin) {
            return [=](Arrangement& list) {
                const int staying = find(list, twin);
                list.apply(list.delete_entries({find(list, deleted)}));
                list.apply(list.rename(staying, deleted));
            };
        };
        const std::vector<Case> cases{
            {{"song", "song2"}, u"song zz"_s, rename_to(u"song"_s, u"song2"_s)},
            {{"Album/1", "Album/2", "Copy/1", "Copy/2"}, u"Album(1 2) zz"_s, rename_to(u"Album"_s, u"Copy"_s)},
            {{"Album/song", "song"}, u"song Album() zz"_s, [](Arrangement& list) {
                 const int album = find(list, u"Album"_s);
                 const std::vector<int> top = list.children(top_entry);
                 list.apply(list.delete_entries({*std::ranges::find_if(top, [album](int entry) { return entry != album; })}));
                 list.apply(list.move({list.children(album).front()}, top_entry, 0).change);
             }}};
        const fs::file_time_type time = fs::file_time_type::clock::now();
        for (const Case& one : cases) {
            on_image::clear(m_root);
            for (const std::string& file : one.files) {
                fs::create_directories((m_root / file).parent_path());
                on_image::make_file(m_root / file, small);
                fs::last_write_time(m_root / file, time);
            }
            Arrangement list = read();
            one.wish(list);
            list.apply(list.add(Incoming{{source("zz", 3 * megabyte)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
            std::stop_source stop;
            const auto result = write_drive(
                m_root, list.seen(), list.write_plan(),
                [&stop](const WriteProgress& progress) {
                    if (progress.phase == WritePhase::copying && progress.bytes_done > 0) {
                        stop.request_stop();
                    }
                },
                stop.get_token());
            QCOMPARE(failed(result).kind, ErrorKind::cancelled);
            const Arrangement kept = list.rebased(read_contents(m_root));
            QVERIFY(!kept.has_deletions());
            const auto again = write_drive(m_root, kept.seen(), kept.write_plan(), no_report, {});
            QVERIFY2(again, again ? "" : qPrintable(message(again.error())));
            QCOMPARE(on_image::listed(m_root), one.wanted);
        }
    }

    // The new folder waits for its name in the work folder, with a file of the drive in it already: what a stop takes away
    // there is new throughout.
    void a_stop_while_copying_keeps_a_file_moved_into_a_waiting_folder() {
        const std::string keep = bytes_of("keep.mp3", small);
        make_filled({{"d/", ""}, {"d/old", bytes_of("old", smaller)}, {"keep.mp3", keep}});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"d"_s)}));
        list.apply(list.add(Incoming{{folder("d"), source("new", 3 * megabyte, 0)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const std::vector<int> top = list.children(top_entry);
        const auto added = std::ranges::find_if(top, [&list](int entry) { return list.name(entry) == u"d"_s && !list.is_deleted(entry); });
        QVERIFY(added != top.end());
        list.apply(list.move({find(list, u"keep.mp3"_s)}, *added, 0).change);
        QCOMPARE(listed(list, top_entry), u"d(keep.mp3 new)"_s);
        std::stop_source stop;
        bool waited = false;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&](const WriteProgress& progress) {
                if (progress.phase == WritePhase::copying && progress.bytes_done > 0) {
                    waited = waited || fs::exists(m_root / first_work_folder / "d" / "keep.mp3");
                    stop.request_stop();
                }
            },
            stop.get_token());
        QCOMPARE(failed(result).kind, ErrorKind::cancelled);
        QVERIFY(waited);
        QVERIFY(holds_the_content(keep));
        const Arrangement kept = list.rebased(read_contents(m_root));
        const auto again = write_drive(m_root, kept.seen(), kept.write_plan(), no_report, {});
        QVERIFY2(again, again ? "" : qPrintable(message(again.error())));
        QCOMPARE(on_image::listed(m_root), u"d(keep.mp3 new)"_s);
        QCOMPARE(on_image::read_file(m_root / "d/keep.mp3"), keep);
    }

    // The same, with the folder the parked entry was seen in swapped by name with another: it comes back into that
    // folder under its new name, not into the other folder that now has the old one.
    void a_stop_while_copying_brings_a_parked_entry_back_into_its_moved_folder() {
        make({"P/", "P/X/", "P/X/song.mp3", "P/Y/", "P/Y/other", "R/", "a"});
        Arrangement list = read();
        list.apply(list.move({find(list, u"song.mp3"_s)}, top_entry, 0).change);
        list.apply(list.delete_entries({find(list, u"X"_s)}));
        const int renamed = find(list, u"Y"_s);
        list.apply(list.rename(renamed, u"X"_s));
        list.apply(list.add(Incoming{{source("new", 3 * megabyte)}, {}}, renamed, 0, DuplicatePolicy::leave_out));
        const int folder_p = find(list, u"P"_s);
        const int folder_r = find(list, u"R"_s);
        list.apply(list.rename(folder_r, u"T"_s));
        list.apply(list.rename(folder_p, u"R"_s));
        list.apply(list.rename(folder_r, u"P"_s));
        std::stop_source stop;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&stop](const WriteProgress& progress) {
                if (progress.phase == WritePhase::copying && progress.bytes_done > 0) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        QCOMPARE(failed(result).kind, ErrorKind::cancelled);
        QVERIFY(!has_work_folder(m_root));
        // The folder seen as P is R now, and Y is back in it with its file; the folder now named P has no Y.
        QVERIFY(fs::exists(m_root / "R/Y/other"));
        QVERIFY(!fs::exists(m_root / "P/Y"));
        const Arrangement kept = list.rebased(read_contents(m_root));
        const auto again = write_drive(m_root, kept.seen(), kept.write_plan(), no_report, {});
        QVERIFY2(again, again ? "" : qPrintable(message(again.error())));
        QVERIFY(!has_work_folder(m_root));
        QVERIFY(fs::exists(m_root / "R/X/other"));
        QCOMPARE(fs::file_size(m_root / "R/X/new"), 3 * megabyte);
        QVERIFY(fs::exists(m_root / "song.mp3"));
    }

    // A stop while a copy waits for a name brings the parked entry back where it was seen, under its seen name,
    // not as "X (2)" for the next run to find.
    void a_stop_while_copying_brings_a_parked_entry_back_where_it_was_seen() {
        make({"X/", "X/song.mp3", "Y/", "Y/other", "a"});
        Arrangement list = read();
        // song.mp3 out of X, X deleted, Y renamed to X, a file added to what X is to be.
        list.apply(list.move({find(list, u"song.mp3"_s)}, top_entry, 0).change);
        list.apply(list.delete_entries({find(list, u"X"_s)}));
        const int renamed = find(list, u"Y"_s);
        list.apply(list.rename(renamed, u"X"_s));
        list.apply(list.add(Incoming{{source("new", 3 * megabyte)}, {}}, renamed, 0, DuplicatePolicy::leave_out));
        std::stop_source stop;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&stop](const WriteProgress& progress) {
                if (progress.phase == WritePhase::copying && progress.bytes_done > 0) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        QCOMPARE(failed(result).kind, ErrorKind::cancelled);
        // The parked folder went back under its seen name, and no work folder is left behind.
        QVERIFY(!has_work_folder(m_root));
        const QString left = on_image::listed(m_root);
        QVERIFY(left.contains(u"Y(other)"_s));
        QVERIFY(left.contains(u"X()"_s));
        QVERIFY(!left.contains(u" (2)"_s));
        // The same wishes go on from there, without a second copy of a name.
        const Arrangement kept = list.rebased(read_contents(m_root));
        const auto again = write_drive(m_root, kept.seen(), kept.write_plan(), no_report, {});
        QVERIFY2(again, again ? "" : qPrintable(message(again.error())));
        QVERIFY(!has_work_folder(m_root));
        const QString after = on_image::listed(m_root);
        QVERIFY(!after.contains(u" (2)"_s));
        QVERIFY(after.contains(u"X(new other)"_s));
        QCOMPARE(fs::file_size(m_root / "X/new"), 3 * megabyte);
        QVERIFY(fs::exists(m_root / "song.mp3"));
    }

    // The copy is on the drive before it gets its name: every rename of it follows a flush of the whole drive, which puts
    // the list of the free clusters there before the copy's entry, and then an fsync of the copy.
    void fsyncs_a_copy_before_it_gets_its_name() {
        make({"a"});
        Arrangement list = read();
        list.apply(list.add(Incoming{{source("one", small), source("two", smaller)}, {}}, top_entry, 1,
                            DuplicatePolicy::leave_out));
        const std::vector<Call> calls = recorded_write(list);
        const std::map<std::string, std::uintmax_t> sizes{{"one", small}, {"two", smaller}};
        int renamed = 0;
        std::optional<std::uintmax_t> synced;
        const Call* before = nullptr;
        for (const Call& call : calls) {
            if (call.change == Change::fsync && call.path.filename() == unfinished_copy) {
                QVERIFY(before != nullptr && before->change == Change::syncfs && before->path == call.path);
                synced = call.size;
            } else if (is_the_copy_getting_its_name(call)) {
                // All of it: nothing was written behind the sync.
                QCOMPARE(synced, sizes.at(call.to.filename().string()));
                ++renamed;
                synced.reset();
            }
            before = &call;
        }
        QCOMPARE(renamed, 2);
    }

    // That a copy left its folder is on the drive before its new name can be: a pull then leaves no second name on its
    // clusters. The mark beside it takes the sector there.
    void writes_back_that_a_copy_left_its_folder() {
        make({"a", "d/"});
        Arrangement list = read();
        list.apply(list.add(Incoming{{source("one", small), source("two", smaller)}, {}}, find(list, u"d"_s), 0,
                            DuplicatePolicy::leave_out));
        const std::vector<Call> calls = recorded_write(list);
        int renamed = 0;
        for (auto call = calls.begin(); call != calls.end(); ++call) {
            if (is_the_copy_getting_its_name(*call)) {
                QCOMPARE(call->path.parent_path(), m_root / copy_folder);
                // A report is no work on the drive.
                const auto next = std::find_if(std::next(call), calls.end(),
                                               [](const Call& later) { return later.change != Change::report; });
                QVERIFY(next != calls.end());
                QCOMPARE(next->change, Change::fsync);
                QCOMPARE(next->path, m_root / copy_folder / folder_mark);
                ++renamed;
            }
        }
        QCOMPARE(renamed, 2);
    }

    // A removed name is off the drive before the clusters are free: each removal is held until its folder is synced.
    void takes_deleted_names_off_the_drive_before_their_clusters_are_free() {
        make({"a", "gone", "d/", "d/x", "d/y", "e/", "e/z", "e/kept"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"gone"_s), find(list, u"d"_s), find(list, u"z"_s)}));
        check_off_the_drive_before_free(recorded_write(list));
        QCOMPARE(on_image::listed(m_root), u"a e(kept)"_s);
    }

    // A pull amid the deletions of a stopped write is no different.
    void takes_deleted_names_off_the_drive_when_it_is_stopped() {
        make({"a", "b", "c", "d"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"b"_s), find(list, u"c"_s), find(list, u"d"_s)}));
        std::vector<Call> calls;
        std::stop_source stop;
        int deletions = 0;
        recorded_calls() = &calls;
        const auto stopped = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&](const WriteProgress& progress) {
                if (progress.phase == WritePhase::deleting && ++deletions == stop_at_deletion) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        recorded_calls() = nullptr;
        QCOMPARE(failed(stopped).kind, ErrorKind::cancelled);
        const auto last = std::ranges::find_last_if(calls, [](const Call& call) { return call.change == Change::unlink; });
        QVERIFY(last.size() > 1);
        QCOMPARE(last[1].change, Change::fsync);
        QVERIFY(last[1].held > 0);
    }

    // Nor is one amid the removal of a copy that waited for the name of a file still there.
    void takes_a_waiting_copy_off_the_drive_when_it_is_stopped() {
        make({"a", "song"});
        const std::uintmax_t old_size = fs::file_size(m_root / "song");
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"song"_s)}));
        list.apply(list.add(Incoming{{source("song", megabyte), source("zz", 4 * megabyte)}, {}}, top_entry, 1,
                            DuplicatePolicy::leave_out));
        const fs::path work = m_root / first_work_folder;
        check_waiting_copy_went(recorded_until_stopped_at_zz(list), {work / "song"}, work);
        QCOMPARE(on_image::listed(m_root), u"a song"_s);
        QCOMPARE(fs::file_size(m_root / "song"), old_size);
    }

    void takes_a_waiting_folder_off_the_drive_when_it_is_stopped() {
        make({"a", "Album/", "Album/old"});
        const Arrangement list = with_album_replaced(read());
        const fs::path work = m_root / first_work_folder;
        const fs::path album = work / "Album";
        check_waiting_copy_went(recorded_until_stopped_at_zz(list), {album / "one", album / "in/two", album / "in", album}, work);
        QCOMPARE(on_image::listed(m_root), u"a Album(old)"_s);
    }

    // A copy that cannot be removed keeps nothing of the drive in a work folder: Y waits for the name of X, which a file left.
    void a_waiting_copy_that_stays_keeps_nothing_of_the_drive_waiting() {
        make({"a", "Album/", "Album/old", "q/", "q/X/", "q/X/song", "q/Y/", "q/Y/other"});
        std::map<std::string, std::string> expected = files_on(m_root);
        auto song = expected.extract("q/X/song");
        song.key() = "song";
        expected.insert(std::move(song));
        Arrangement list = read();
        list.apply(list.move({find(list, u"song"_s)}, top_entry, 0).change);
        list.apply(list.delete_entries({find(list, u"X"_s)}));
        list.apply(list.rename(find(list, u"Y"_s), u"X"_s));
        list = with_album_replaced(std::move(list));
        const fs::path stuck = m_root / first_work_folder / "Album";
        bool waited = false;
        bool refused = false;
        error_of_rmdir() = [&](const fs::path& path) {
            if (path != stuck) {
                return 0;
            }
            refused = true;
            waited = fs::exists(m_root / "q" / first_work_folder / "X" / "other");
            return EIO;
        };
        static_cast<void>(recorded_until_stopped_at_zz(list));
        error_of_rmdir() = {};
        QVERIFY(refused && waited);
        QCOMPARE(files_on(m_root), expected);
        QVERIFY(!has_work_folder(m_root / "q"));
    }

    // The list of the clusters says that a new folder's is taken before the folder has its name.
    void writes_back_a_new_folder_before_anything_comes_into_it() {
        make({"a"});
        Arrangement list = read();
        list.apply(list.add(Incoming{{folder("n"), source("one", small, 0)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const std::vector<Call> calls = recorded_write(list);
        std::set<std::string> made;
        for (auto call = calls.begin(); call != calls.end(); ++call) {
            if (call->change == Change::mkdir) {
                QVERIFY(std::next(call) != calls.end());
                QCOMPARE(std::next(call)->change, Change::fsync);
                QCOMPARE(std::next(call)->path, call->path);
                made.insert(call->path.filename().string());
            }
        }
        QVERIFY(made.contains("n") && made.contains(copy_folder));
    }

    // What a pull leaves is the drive as of the last flush: the moves are on it before the first copy, every copy before
    // a file it replaces goes, and what came back out of a work folder before the next change.
    void flushes_the_moves_before_it_copies_and_the_copies_before_it_deletes() {
        make({"TIDYSTK1/", "TIDYSTK1/left", "gone", "d/", "d/old", "moved", "song"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"gone"_s), find(list, u"d"_s), find(list, u"song"_s)}));
        list.apply(list.rename(find(list, u"moved"_s), u"renamed"_s));
        list.apply(list.add(Incoming{{folder("d"), source("new", small, 0), source("song", smaller)}, {}}, top_entry, 0,
                            DuplicatePolicy::leave_out));
        const std::vector<Call> calls = recorded_write(list);
        const auto moved = std::ranges::find_if(calls, [](const Call& call) {
            return call.change == Change::rename && call.to.filename() == "renamed";
        });
        const auto copying = std::ranges::find_if(calls, [](const Call& call) {
            return call.change == Change::report && call.phase == WritePhase::copying;
        });
        QVERIFY(moved < copying && copying != calls.end());
        QVERIFY(flushed_between(moved, copying));
        auto last_copy = calls.end();
        for (auto call = calls.begin(); call != calls.end(); ++call) {
            last_copy = is_the_copy_getting_its_name(*call) ? call : last_copy;
        }
        QVERIFY(last_copy != calls.end());
        const auto late = std::find_if(last_copy, calls.end(), [this](const Call& call) {
            return call.change == Change::unlink && call.path.parent_path() != m_root / copy_folder;
        });
        QVERIFY(late != calls.end());
        QVERIFY(flushed_between(last_copy, late));
        check_flushed_after_coming_back(calls);
    }

    // Each phase of the renames that set a folder's order is on the drive before the next one starts.
    void flushes_each_phase_of_a_folders_order() {
        make({"d/", "d/b", "d/a"});
        std::vector<Call> calls;
        recorded_calls() = &calls;
        set_order(m_root / "d", {"a", "b"});
        recorded_calls() = nullptr;
        int phases = 0;
        bool flushed = true;
        std::pair<fs::path, fs::path> between;
        for (const Call& call : calls) {
            if (call.change == Change::syncfs) {
                flushed = true;
            } else if (call.change == Change::rename) {
                const std::pair<fs::path, fs::path> now{call.path.parent_path(), call.to.parent_path()};
                if (now != between) {
                    QVERIFY2(flushed, call.path.c_str());
                    between = now;
                    ++phases;
                }
                flushed = false;
            }
        }
        QVERIFY(flushed);
        // Into the first work folder, into the second, and back.
        QCOMPARE(phases, 3);
    }

    // The plug pass moves batches that double, and each, or the plug in place of what it took back, is on the drive
    // before the next one starts.
    void flushes_each_batch_of_the_plug_pass() {
        if (m_root.filename().string() != label_between_the_files) {
            // Asked for by name on another image: a failure; in a whole run on one: a skip.
            if (QCoreApplication::arguments().contains(QTest::currentTestFunction())) {
                QFAIL("this test needs the image whose label sits between the files");
            }
            QSKIP("runs on the image whose label sits between the files");
        }
        std::vector<std::string> files;
        files.reserve(label_slot + shorts_behind_the_label);
        for (std::size_t number = 0; number < label_slot + shorts_behind_the_label; ++number) {
            files.push_back(std::format("s{}", number));
        }
        make(files);
        make({long_name});
        Names wanted{long_name};
        wanted.insert(wanted.end(), files.begin(), files.end());
        std::vector<Call> calls;
        recorded_calls() = &calls;
        set_order(m_root, wanted);
        recorded_calls() = nullptr;
        const fs::path first = m_root / first_work_folder;
        const fs::path second = m_root / second_work_folder;
        const auto moves_between = [](const Call& call, const fs::path& from, const fs::path& to) {
            return call.change == Change::rename && call.path.parent_path() == from && call.to.parent_path() == to;
        };
        // The plug pass's way back comes behind the last move of the first work folder into the second.
        auto start = calls.begin();
        for (auto call = calls.begin(); call != calls.end(); ++call) {
            start = moves_between(*call, first, second) ? std::next(call) : start;
        }
        std::size_t batch = 1;
        std::size_t in = 0;
        std::size_t back = 0;
        int taken_back = 0;
        for (auto call = start; call != calls.end(); ++call) {
            if (moves_between(*call, second, m_root)) {
                ++in;
            } else if (moves_between(*call, m_root, second)) {
                ++back;
            } else if (call->change == Change::syncfs && in + back > 0) {
                QVERIFY2(in <= batch, qPrintable(u"%1 entries came in a batch of %2"_s.arg(in).arg(batch)));
                taken_back += back > 0 ? 1 : 0;
                batch = back > 0 ? 1 : batch * 2;
                in = 0;
                back = 0;
            } else if (call->change == Change::rmdir) {
                // The plugs go once the entries are back for good.
                QCOMPARE(in + back, std::size_t{0});
            }
        }
        QCOMPARE(in + back, std::size_t{0});
        QVERIFY(taken_back > 0);
        QCOMPARE(names_in(m_root), wanted);
    }

    // Each step of giving files clusters of their own is on the drive before the next: the copies, that their folder is
    // whole, the removal of the old files, that of TIDYSTK.TMP. Nothing is written between the last three, as clusters that
    // TIDYSTK.TMP holds are free by then.
    void flushes_each_step_of_copying_files_anew() {
        make({"b", "a"});
        static_cast<void>(make_twins("song"));
        const std::vector<Call> calls = recorded_write(read());
        const fs::path mark = m_root / rescue_folders.front() / folder_mark;
        const auto of = [&calls](Change change, const fs::path& path) {
            return std::ranges::find_if(calls, [&](const Call& call) { return call.change == change && call.path == path; });
        };
        const auto old_goes = of(Change::unlink, m_root / "song");
        const auto unfinished_goes = of(Change::unlink, m_root / unfinished_copy);
        QVERIFY(old_goes != calls.end() && unfinished_goes != calls.end());
        QVERIFY(calls.begin() + 2 < old_goes && old_goes < unfinished_goes);
        const Call& whole = *std::prev(old_goes);
        QCOMPARE(whole.change, Change::fsync);
        QCOMPARE(whole.path, mark);
        QCOMPARE(std::prev(old_goes, 2)->change, Change::syncfs);
        QCOMPARE(std::next(old_goes)->change, Change::fsync);
        QCOMPARE(std::next(old_goes)->path, m_root);
        QCOMPARE(std::next(old_goes)->held, 1);
        QVERIFY(std::all_of(old_goes, unfinished_goes, [](const Call& call) {
            return call.change == Change::unlink || call.change == Change::fsync;
        }));
        QCOMPARE(std::next(unfinished_goes)->change, Change::fsync);
        QCOMPARE(std::next(unfinished_goes)->path, m_root);
        const auto back = std::ranges::find_if(calls, is_the_copy_getting_its_name);
        QVERIFY(unfinished_goes < back && back != calls.end());
        QCOMPARE(back->to, m_root / "song");
        QVERIFY(flushed_between(unfinished_goes, back));
    }

    // The write ends, and reports a failure, only once everything is on the drive.
    void flushes_the_drive_before_the_write_ends_or_fails() {
        make({"a"});
        Arrangement list = read();
        // Appended: no order is set behind the copy, and nothing but the end of the write flushes its new name.
        list.apply(list.add(Incoming{{source("new", 3 * megabyte)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        std::vector<Call> calls;
        std::stop_source stop;
        recorded_calls() = &calls;
        const auto stopped = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&stop](const WriteProgress& progress) {
                record_report(progress);
                if (progress.phase == WritePhase::copying && progress.bytes_done > 0) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        recorded_calls() = nullptr;
        QCOMPARE(failed(stopped).kind, ErrorKind::cancelled);
        QVERIFY(!calls.empty());
        // Behind the last chunk and the removal of what was copied of it.
        QCOMPARE(calls.back().change, Change::syncfs);
        list = list.rebased(read_contents(m_root));
        calls = recorded_write(list);
        QVERIFY(std::ranges::any_of(calls, is_the_copy_getting_its_name));
        QCOMPARE(calls.back().change, Change::syncfs);
    }

    void a_flush_that_fails_ends_the_write_data() {
        QTest::addColumn<bool>("copied_anew");
        QTest::newRow("copies, deletions and orders") << false;
        // On FAT, where closing a written file takes 0.1 s, this would take 10 s, for the same calls.
        if (!is_fat(m_root)) {
            QTest::newRow("files copied anew") << true;
        }
    }

    // Each flush of the write fails once, those of one call, place and phase as one: the write ends there and says so, and
    // no file of the drive is gone, but a replaced one whose copy is there. Two flushes tell of no failure: the one before
    // TIDYSTK.TMP is read, which then stays, and the one behind the removal of what is ours alone.
    void a_flush_that_fails_ends_the_write() {
        QFETCH(const bool, copied_anew);
        constexpr std::uintmax_t some_clusters = std::uintmax_t{64} << 10U;
        constexpr std::size_t most_flushes = 40;
        const IncomingEntry replacement = source("a", small);
        const IncomingEntry fresh = source("new", smaller, 0);
        std::vector<std::string> kept;
        std::string replaced;
        const auto set_up = [&] {
            on_image::clear(m_root);
            make({"d/", "d/z", "d/y", "b"});
            kept = {on_image::read_file(m_root / "d/z"), on_image::read_file(m_root / "d/y"), on_image::read_file(m_root / "b")};
            if (copied_anew) {
                kept.push_back(make_twins("song", some_clusters));
                return read();
            }
            replaced = std::string(grown, 'a');
            make_filled({{"a", replaced}});
            on_image::make_file(m_root / "gone", megabyte);
            Arrangement list = read();
            list.apply(list.delete_entries({find(list, u"a"_s), find(list, u"gone"_s)}));
            list.apply(list.add(Incoming{{folder("n"), fresh, replacement}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
            list.apply(list.sort(top_entry, SortKey::name));
            return list;
        };
        using Flush = std::tuple<std::string, fs::path, WritePhase>;
        std::set<Flush> tried;
        for (;;) {
            QVERIFY(tried.size() <= most_flushes);
            const Arrangement list = set_up();
            WritePhase phase = WritePhase::checking;
            bool replaced_goes = false;
            QString failing;
            error_of_flush() = [&](std::string_view call, const fs::path& path) {
                const std::vector<fs::path> held = removed_and_held();
                const bool only_ours = !held.empty() && std::ranges::all_of(held, [this](const fs::path& removed) {
                    return removed.lexically_relative(m_root).string().starts_with("TIDYSTK");
                });
                const bool is_read = call == "syncfs" && path == m_root / unfinished_copy;
                if (!failing.isEmpty() || only_ours || is_read || !tried.emplace(call, path, phase).second) {
                    return 0;
                }
                failing = u"%1 of %2 in phase %3"_s.arg(QString::fromStdString(std::string(call)),
                                                        QString::fromStdString(path.string()))
                              .arg(static_cast<int>(phase));
                return EIO;
            };
            const auto result = write_drive(
                m_root, list.seen(), list.write_plan(),
                [&](const WriteProgress& progress) {
                    phase = progress.phase;
                    replaced_goes = replaced_goes || (phase == WritePhase::deleting && progress.name == "a");
                },
                {});
            error_of_flush() = {};
            if (failing.isEmpty()) {
                QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
                QCOMPARE(on_image::listed(m_root), copied_anew ? u"d(z y) b song"_s : u"a b d(y z) n(new)"_s);
                break;
            }
            QVERIFY2(!result, qPrintable(failing));
            QCOMPARE(result.error().kind, ErrorKind::drive_failed);
            for (const std::string& content : kept) {
                QVERIFY2(holds_the_content(content), qPrintable(failing));
            }
            if (!copied_anew) {
                QVERIFY2(holds_the_content(replaced_goes ? on_image::read_file(replacement.path) : replaced), qPrintable(failing));
            }
        }
        for (const char* call : {"fsync", "syncfs", "close"}) {
            QVERIFY2(std::ranges::any_of(tried, [call](const Flush& flush) { return std::get<0>(flush) == call; }), call);
        }
    }

    // Every rename follows a report that the window tells as "do not unplug": of what an interrupted run left, of the
    // moves, and of those behind a deletion.
    void renames_nothing_while_it_only_looks() {
        make({"TIDYSTK1/", "TIDYSTK1/left", "a", "b", "c", "d/"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"c"_s)}));
        list.apply(list.rename(find(list, u"a"_s), u"a2"_s));
        list.apply(list.move({find(list, u"b"_s)}, find(list, u"d"_s), 0).change);
        WritePhase phase = WritePhase::checking;
        std::vector<std::pair<std::string, WritePhase>> renames;
        std::vector<Call> calls;
        const auto take_calls = [&] {
            for (const Call& call : std::exchange(calls, {})) {
                if (call.change == Change::rename) {
                    renames.emplace_back(call.to.filename(), phase);
                }
            }
        };
        recorded_calls() = &calls;
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), [&](const WriteProgress& progress) {
            take_calls();
            phase = progress.phase;
        }, {});
        recorded_calls() = nullptr;
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(on_image::listed(m_root), u"a2 d(b) left"_s);
        for (const char* name : {"left", "a2", "b"}) {
            const auto first = std::ranges::find(renames, name, &std::pair<std::string, WritePhase>::first);
            QVERIFY2(first != renames.end(), name);
            QCOMPARE(first->second, WritePhase::moving);
        }
    }

    void a_failure_after_an_old_file_went_keeps_the_copy_of_the_next() {
        make({"a", "b"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"a"_s), find(list, u"b"_s)}));
        list.apply(list.add(Incoming{{source("a", megabyte), source("b", megabyte)}, {}}, top_entry, 0,
                            DuplicatePolicy::leave_out));
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [this](const WriteProgress& progress) {
                // b goes first; a is then not as it was seen.
                if (progress.phase == WritePhase::deleting && progress.name == "b") {
                    fs::resize_file(m_root / "a", grown);
                }
            },
            {});
        QCOMPARE(failed(result).kind, ErrorKind::changed);
        // The new b is in its place; the new a waits beside the old a, which is not deleted.
        QCOMPARE(fs::file_size(m_root / "b"), megabyte);
        QCOMPARE(fs::file_size(m_root / "a"), grown);
        QCOMPARE(fs::file_size(m_root / "TIDYSTK1/a"), megabyte);
    }

    // An entry that cannot come back out of one folder's work folder does not keep those of another folder in theirs.
    void a_failure_brings_back_what_waits_in_every_folder() {
        make({"p/", "p/song", "q/", "q/song"});
        Arrangement list = read();
        const std::array folders{find(list, u"p"_s), find(list, u"q"_s)};
        list.apply(list.delete_entries({list.children(folders[0]).front(), list.children(folders[1]).front()}));
        const IncomingEntry replacement = source("song", small);
        for (const int folder : folders) {
            list.apply(list.add(Incoming{{replacement}, {}}, folder, 0, DuplicatePolicy::leave_out));
        }
        int deletions = 0;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&](const WriteProgress& progress) {
                // q/song goes first; p/song is then not as it was seen.
                if (progress.phase == WritePhase::deleting && ++deletions == 2) {
                    fs::resize_file(m_root / "p/song", grown);
                }
            },
            {});
        QCOMPARE(failed(result).kind, ErrorKind::changed);
        const std::string copy = on_image::read_file(replacement.path);
        QCOMPARE(fs::file_size(m_root / "p/song"), grown);
        QCOMPARE(on_image::read_file(m_root / "p" / first_work_folder / "song"), copy);
        QCOMPARE(on_image::read_file(m_root / "q/song"), copy);
        QVERIFY(!has_work_folder(m_root / "q"));
    }

    // The folder an entry was seen in is deleted and another has its name when the write fails: the entry goes where it
    // was wanted, not into that one.
    void a_failure_brings_nothing_into_a_folder_that_took_a_deleted_one_s_name() {
        make({"D/", "D/x", "T/", "T/y/", "T/y/k", "E/"});
        const std::uintmax_t size = fs::file_size(m_root / "D/x");
        Arrangement list = read();
        const int deleted = find(list, u"D"_s);
        const int moved = find(list, u"x"_s);
        list.apply(list.move({find(list, u"k"_s)}, top_entry, 0).change);
        list.apply(list.delete_entries({find(list, u"y"_s)}));
        list.apply(list.move({moved}, find(list, u"T"_s), 0).change);
        list.apply(list.rename(moved, u"y"_s));
        list.apply(list.delete_entries({deleted}));
        list.apply(list.rename(find(list, u"E"_s), u"D"_s));
        QCOMPARE(listed(list, top_entry), u"k T(y) D()"_s);
        bool refused = false;
        error_of_rename() = [&](const fs::path&, const fs::path& to) {
            // D has its new name then, and x still waits.
            return to == m_root / "T/y" && !std::exchange(refused, true) ? EIO : 0;
        };
        const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        error_of_rename() = {};
        QVERIFY(refused);
        QCOMPARE(failed(result).kind, ErrorKind::drive_failed);
        QVERIFY(fs::is_empty(m_root / "D"));
        QVERIFY(fs::is_regular_file(m_root / "T/y"));
        QCOMPARE(fs::file_size(m_root / "T/y"), size);
        QVERIFY(!has_work_folder(m_root / "T"));
    }

    void a_source_lost_keeps_the_old_file() {
        make({"a", "song"});
        const std::uintmax_t old_song_size = fs::file_size(m_root / "song");
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"song"_s)}));
        const IncomingEntry lost = source("lost", small);
        list.apply(list.add(Incoming{{source("song", megabyte), lost}, {}}, top_entry, 1, DuplicatePolicy::leave_out));
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&lost](const WriteProgress& progress) {
                if (progress.name == "song") {
                    fs::remove(lost.path);
                }
            },
            {});
        QCOMPARE(failed(result), (Error{ErrorKind::source_unreadable, "lost"}));
        QCOMPARE(fs::file_size(m_root / "song"), old_song_size);
        QVERIFY(fs::exists(m_root / "a"));
        // The copy that was whole is made again by the next run, not listed under a free name.
        QVERIFY(!fs::exists(m_root / first_work_folder));
        QCOMPARE(on_image::listed(read_contents(m_root)), u"a song"_s);
    }

    void a_source_that_changes_its_size_while_it_is_copied_keeps_the_old_file_data() {
        QTest::addColumn<quint64>("size_then");
        QTest::newRow("cut") << quint64{megabyte};
        QTest::newRow("grown") << quint64{4 * megabyte};
    }

    // Another program cuts or lengthens the source meanwhile: what was read is no whole file, and the old one stays.
    void a_source_that_changes_its_size_while_it_is_copied_keeps_the_old_file() {
        QFETCH(const quint64, size_then);
        make({"a", "song"});
        const std::uintmax_t old_song_size = fs::file_size(m_root / "song");
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"song"_s)}));
        const IncomingEntry song = source("song", 3 * megabyte);
        list.apply(list.add(Incoming{{song}, {}}, top_entry, 1, DuplicatePolicy::leave_out));
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&song, size_then](const WriteProgress& progress) {
                if (progress.phase == WritePhase::copying && progress.bytes_done == megabyte) {
                    fs::resize_file(song.path, size_then);
                }
            },
            {});
        QCOMPARE(failed(result), (Error{ErrorKind::source_unreadable, "song"}));
        QCOMPARE(fs::file_size(m_root / "song"), old_song_size);
        QCOMPARE(on_image::listed(m_root), u"a song"_s);
        QVERIFY(!read_contents(m_root).unfinished);
    }

    void deletes_first_to_make_room() {
        make({"a", "big", "z"});
        constexpr std::uintmax_t clusters_left = 4;
        fill("big", clusters_left);
        Arrangement list = read();
        const IncomingEntry arriving = source("arriving", 2 * megabyte);
        list.apply(list.add(Incoming{{arriving}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const QString before = on_image::listed(m_root);
        QCOMPARE(failed(write_drive(m_root, list.seen(), list.write_plan(), no_report, {})).kind,
             ErrorKind::no_space_for_files);
        QCOMPARE(on_image::listed(m_root), before);
        list.apply(list.delete_entries({find(list, u"big"_s)}));
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(on_image::listed(m_root), u"arriving a z"_s);
    }

    // The old file stays until the new one is whole, so both must fit.
    void a_replacement_needs_room_for_both() {
        make({"a", "big"});
        constexpr std::uintmax_t clusters_left = 4;
        fill("big", clusters_left);
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"big"_s)}));
        list.apply(list.add(Incoming{{source("big", 2 * megabyte)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const QString before = on_image::listed(m_root);
        const std::uintmax_t old_size = fs::file_size(m_root / "big");
        QCOMPARE(failed(write_drive(m_root, list.seen(), list.write_plan(), no_report, {})).kind,
             ErrorKind::no_space_for_files);
        QCOMPARE(on_image::listed(m_root), before);
        QCOMPARE(fs::file_size(m_root / "big"), old_size);
    }

    void the_window_says_too_large_where_the_write_refuses_data() {
        QTest::addColumn<QString>("plan");
        for (const char* plan : {"small files", "small files deleted", "a file replaced", "a new folder", "a copy left behind",
                                 "a folder left out of order", "an order alone", "an unfinished copy", "an unfinished copy like a file",
                                 "an unfinished copy like a file in a folder", "a rescued file", "a rescued file and new ones",
                                 "a rescued file and its old one"}) {
            QTest::newRow(plan) << QString::fromLatin1(plan);
        }
    }

    // The window and the write count alike: from no free cluster on, one more at a time, until the write goes through.
    void the_window_says_too_large_where_the_write_refuses() {
        QFETCH(const QString, plan);
        const Crowded crowded = make_crowded(plan);
        constexpr std::uintmax_t most_clusters = 200;
        // Older than TIDYSTK.TMP, so that little is read of what only fills the drive.
        constexpr std::int64_t an_hour = std::int64_t{60} * 60;
        made_earlier() = [](const fs::path& path) { return path.filename() == "full" || path.filename() == "rest" ? an_hour : 0; };
        const auto restore = qScopeGuard([] { made_earlier() = {}; });
        leave_free("full", most_clusters);
        bool refused = false;
        bool written = false;
        for (std::uintmax_t left = 0; left < most_clusters && !written; ++left) {
            leave_free("rest", left);
            Arrangement list = read();
            if (!crowded.deleted.isEmpty()) {
                std::vector<int> going;
                std::ranges::transform(crowded.deleted, std::back_inserter(going), [&list](const QString& name) { return find(list, name); });
                list.apply(list.delete_entries(going));
            }
            if (crowded.reorders) {
                const int album = find(list, u"d"_s);
                list.apply(list.move({list.children(album).back()}, album, 0).change);
            } else {
                list.apply(list.add(crowded.incoming, top_entry, 0, DuplicatePolicy::leave_out));
            }
            const QString said = text_of_the_space(list);
            bool began = false;
            const auto result = write_drive(m_root, list.seen(), list.write_plan(), [&began](const WriteProgress& progress) {
                began = began || progress.phase != WritePhase::checking;
            }, {});
            written = result.has_value();
            const bool brings_files = !crowded.incoming.entries.empty();
            QVERIFY2(written || ((brings_files || plan.contains(u"rescued"_s)) && result.error().kind == ErrorKind::no_space_for_files) ||
                         (!brings_files && result.error().kind == ErrorKind::no_space_to_order),
                     written ? "" : qPrintable(message(result.error())));
            // Refused before the drive changes, never for want of room halfway.
            QCOMPARE(began, written);
            // By how much the new files are too large, where it is they that do not fit.
            const bool told = (brings_files && said.contains(u"too large"_s)) || said == u"Too little free space to write"_s;
            QVERIFY2(told != written,
                     qPrintable(u"%1 clusters free, the write %2, the window: %3"_s.arg(left).arg(
                         written ? u"goes through"_s : u"refuses"_s, said)));
            refused = refused || !written;
        }
        QVERIFY(written);
        // There the file stays on its clusters for want of room, and nothing else takes any.
        QCOMPARE(refused, plan != u"an unfinished copy like a file in a folder"_s);
    }

    void a_write_on_a_nearly_full_exfat_drive_goes_through_or_changes_nothing_data() {
        QTest::addColumn<QString>("before");
        QTest::newRow("the write deletes the song written last") << u"song"_s;
        QTest::newRow("another program deleted it") << u"no song"_s;
        QTest::newRow("folders are ordered") << u"folders"_s;
    }

    // Linux does not find every free cluster when few are left (clusters_not_found). The free ones lie side by side, written
    // last, on a drive that is full before and behind them; the write asks for less, or gets more, one at a time.
    void a_write_on_a_nearly_full_exfat_drive_goes_through_or_changes_nothing() {
        QFETCH(const QString, before);
        const bool orders = before == u"folders"_s;
        // Side by side, and so within what the system looks at together or not.
        constexpr std::uintmax_t few_clusters = 30;
        constexpr std::uintmax_t more_clusters = 80;
        constexpr int folders = 15;
        const std::uintmax_t cluster = space().f_frsize;
        // How many clusters stand before the free ones: it looks at 64 together, and one of these places lies within them.
        for (const auto& [clusters_before, most_clusters] :
             std::views::cartesian_product(std::vector<std::uintmax_t>{64, 80, 96, 112},
                                           orders ? std::vector{more_clusters} : std::vector{few_clusters, more_clusters})) {
            on_image::clear(m_root);
            for (int number = 0; orders && number < folders; ++number) {
                const fs::path folder = m_root / std::format("d{}", number);
                fs::create_directory(folder);
                on_image::make_file(folder / "b", 0);
                on_image::make_file(folder / "a", 0);
            }
            on_image::make_file(m_root / "before", clusters_before * cluster);
            on_image::make_file(m_root / "place", most_clusters * cluster);
            leave_free("behind", 0);
            fs::remove(m_root / "place");
            on_image::make_file(m_root / "song", most_clusters * cluster);
            if (before == u"no song"_s) {
                fs::remove(m_root / "song");
            }
            bool written = false;
            for (std::uintmax_t left = 0; left < most_clusters && !written; ++left) {
                if (orders) {
                    fs::remove(m_root / "song");
                    on_image::make_file(m_root / "song", (most_clusters - left) * cluster);
                }
                Arrangement list = read();
                if (orders) {
                    list.apply(list.sort(top_entry, SortKey::name));
                } else {
                    if (const int song = find(list, u"song"_s); song != no_entry) {
                        list.apply(list.delete_entries({song}));
                    }
                    list.apply(list.add(Incoming{{source("new", (most_clusters - left) * cluster)}, {}}, top_entry, 0,
                                        DuplicatePolicy::leave_out));
                }
                const auto free_before = space().f_bavail;
                std::vector<Call> calls;
                recorded_calls() = &calls;
                const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
                recorded_calls() = nullptr;
                written = result.has_value();
                if (written) {
                    QCOMPARE(on_image::listed(m_root), listed(list, top_entry));
                    continue;
                }
                QCOMPARE(result.error().kind, orders ? ErrorKind::no_space_to_order : ErrorKind::no_space_for_files);
                const auto changes = std::ranges::count_if(calls, [](const Call& call) {
                    return call.change != Change::fsync && call.change != Change::syncfs && call.change != Change::report;
                });
                QVERIFY2(changes == 0, std::format("{} clusters before, {} left: {} changes", clusters_before, left, changes).c_str());
                QCOMPARE(read_contents(m_root), list.seen());
                QCOMPARE(space().f_bavail, free_before);
            }
            QCOMPARE(written, most_clusters == more_clusters);
        }
    }

    void the_window_says_too_many_files_where_the_write_refuses_data() {
        QTest::addColumn<QString>("plan");
        for (const char* plan : {"an order", "a file into a folder", "a file into the top folder", "an order beside an unfinished copy"}) {
            QTest::newRow(plan) << QString::fromLatin1(plan);
        }
    }

    // Only on a FAT16 drive, whose top folder holds a fixed number of names: from too many on, one file fewer at a time.
    void the_window_says_too_many_files_where_the_write_refuses() {
        if (!is_fat16()) {
            skip_or_fail_off_fat16();
            return;
        }
        QFETCH(const QString, plan);
        struct stat root_status{};
        QCOMPARE(stat(m_root.c_str(), &root_status), 0);
        constexpr std::uintmax_t fewest_slots_of_a_file = 2;
        auto files = static_cast<int>(static_cast<std::uintmax_t>(root_status.st_size) / slot_bytes / fewest_slots_of_a_file);
        // As the write counts them these alone leave no slot for the rest; on the drive each takes one, so all of them fit.
        --files;
        make({"d/"});
        const auto numbered = [](int number) { return std::format("F{}", number); };
        for (int number = 0; number < files; ++number) {
            on_image::make_file(m_root / numbered(number), 0);
        }
        if (plan.contains(u"unfinished copy"_s)) {
            std::ofstream(m_root / unfinished_copy, std::ios::binary) << cluster_of_a_folder("PHOTO01.DAT");
        }
        bool refused = false;
        bool written = false;
        while (!written && files > 1) {
            Arrangement list = read();
            if (plan.contains(u"order"_s)) {
                list.apply(first_to_the_end(list));
            } else {
                list.apply(list.add(Incoming{{source("new", small)}, {}},
                                    plan == u"a file into a folder"_s ? find(list, u"d"_s) : top_entry, 0, DuplicatePolicy::leave_out));
            }
            const QString said = text_of_the_space(list);
            const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
            written = result.has_value();
            QVERIFY2(written || result.error().kind == ErrorKind::too_many_files, written ? "" : qPrintable(message(result.error())));
            QVERIFY2((said == u"Too many files in the top folder"_s) != written,
                     qPrintable(u"%1 files, the write %2, the window: %3"_s.arg(files).arg(
                         written ? u"goes through"_s : u"refuses"_s, said)));
            refused = refused || !written;
            fs::remove(m_root / numbered(--files));
        }
        QVERIFY(refused && written);
    }

    void a_deleted_name_is_free_for_what_moves_there() {
        make({"a", "d/", "d/a"});
        fs::resize_file(m_root / "d/a", smaller);
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"a"_s)}));
        list.apply(list.move({list.children(find(list, u"d"_s)).front()}, top_entry, 0).change);
        QCOMPARE(list.name_problem(find(list, u"d"_s), u"a"_s), NameProblem::taken);
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(on_image::listed(m_root), u"a d()"_s);
        QCOMPARE(fs::file_size(m_root / "a"), smaller);
    }

    // The folder holds a file that leaves it, so it goes last, and what moves into its name waits for it.
    void a_folder_that_still_holds_a_file_goes_after_the_moves() {
        make({"m/", "m/k", "d/", "d/m"});
        fs::resize_file(m_root / "d/m", smaller);
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"m"_s)}));
        // The file of the deleted folder and the file that takes its name change places.
        const int deleted_folder = find(list, u"m"_s);
        const int kept = list.children(deleted_folder).front();
        const int moving = list.children(find(list, u"d"_s)).front();
        DrivePlan plan = list.write_plan();
        plan[static_cast<std::size_t>(kept)].deleted = false;
        plan[static_cast<std::size_t>(kept)].parent = find(list, u"d"_s);
        plan[static_cast<std::size_t>(find(list, u"d"_s))].children = {kept};
        plan[static_cast<std::size_t>(moving)].parent = top_entry;
        plan.front().children = {moving, find(list, u"d"_s)};
        const auto counts = write_drive(m_root, list.seen(), plan, no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(on_image::listed(m_root), u"m d(k)"_s);
        QCOMPARE(fs::file_size(m_root / "m"), smaller);
        QVERIFY(!read_contents(m_root).unfinished);
    }

    void swaps_and_changes_names() {
        make({"a", "b", "d/", "d/x"});
        fs::resize_file(m_root / "a", smaller);
        fs::resize_file(m_root / "b", small);
        const Arrangement list = read();
        DrivePlan plan = list.plan();
        plan[1].name = "b";
        plan[2].name = "a";
        plan[3].name = "D";
        plan[4].name = "y";
        const auto counts = write_drive(m_root, list.seen(), plan, no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(on_image::listed(m_root), u"b a D(y)"_s);
        QCOMPARE(fs::file_size(m_root / "b"), smaller);
        QCOMPARE(fs::file_size(m_root / "a"), small);
    }

    void a_folder_that_is_deleted_makes_no_boot_file_by_its_new_name() {
        make({"x/", "x/grub.cfg", "y"});
        Arrangement list = read();
        list.apply(list.move({find(list, u"grub.cfg"_s)}, top_entry, 0).change);
        list.apply(list.rename(find(list, u"x"_s), u"grub"_s));
        list.apply(list.delete_entries({find(list, u"grub"_s)}));
        QVERIFY(write_drive(m_root, list.seen(), list.write_plan(), no_report, {}));
        QCOMPARE(on_image::listed(m_root), u"grub.cfg y"_s);
    }

    void a_rename_may_not_make_a_boot_file() {
        make({"x/", "x/BOOT/", "x/BOOT/BOOTX64.EFI", "y"});
        const Arrangement list = read();
        const QString before = on_image::listed(m_root);
        DrivePlan plan = list.plan();
        plan[1].name = "EFI";
        QCOMPARE(failed(write_drive(m_root, list.seen(), plan, no_report, {})).kind, ErrorKind::boot_file);
        QCOMPARE(on_image::listed(m_root), before);
        // Nor a file at the top by its name.
        plan = list.plan();
        plan[2].name = "bootmgr";
        QCOMPARE(failed(write_drive(m_root, list.seen(), plan, no_report, {})).kind, ErrorKind::boot_file);
        QCOMPARE(on_image::listed(m_root), before);
    }

    void never_deletes_what_the_plan_does_not_mark() {
        make({"a", "b", "d/", "d/x"});
        const Arrangement list = read();
        const QString before = on_image::listed(m_root);
        // The refusal's own text is logged; each case pins it, so that no other stop passes for it.
        const auto refused = [&](const DrivePlan& plan, const char* logged) {
            QTest::ignoreMessage(QtWarningMsg, logged);
            const auto result = write_drive(m_root, list.seen(), plan, no_report, {});
            QVERIFY(!result);
            QCOMPARE(failed(result).kind, ErrorKind::stopped);
            QCOMPARE(on_image::listed(m_root), before);
        };
        // Left out without a mark, as a child of a folder that stays.
        DrivePlan plan = list.plan();
        std::erase(plan[3].children, 4);
        refused(plan, "the plan leaves out an entry of the drive");
        // Left out with its folder.
        plan = list.plan();
        std::erase(plan.front().children, 3);
        refused(plan, "the plan leaves out an entry of the drive");
        // Marked, and kept.
        plan = list.plan();
        plan[1].deleted = true;
        refused(plan, "the plan hangs an entry that it deletes");
        // Marked twice: two plan entries hold the one entry of the drive.
        plan = list.plan();
        std::erase(plan.front().children, 1);
        plan[1].deleted = true;
        plan[2].on_drive = 1;
        plan[2].deleted = true;
        std::erase(plan.front().children, 2);
        refused(plan, "the plan holds an entry of the drive twice");
        // In the place of another: one left out while another takes its place.
        plan = list.plan();
        std::erase(plan.front().children, 1);
        plan[2].on_drive = 1;
        refused(plan, "the plan leaves out an entry of the drive");
    }

    void deletes_nothing_when_the_drive_changed() {
        make({"a", "b", "c"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"b"_s)}));
        fs::resize_file(m_root / "c", smaller);
        QCOMPARE(failed(write_drive(m_root, list.seen(), list.write_plan(), no_report, {})).kind, ErrorKind::changed);
        QCOMPARE(on_image::listed(m_root), u"a b c"_s);
        // Nor what is not as it was seen by the time it comes to it.
        list = read();
        list.apply(list.delete_entries({find(list, u"b"_s)}));
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [this](const WriteProgress& progress) {
                if (progress.phase == WritePhase::deleting && progress.name == "b") {
                    fs::resize_file(m_root / "b", grown);
                }
            },
            {});
        QCOMPARE(failed(result).kind, ErrorKind::changed);
        QVERIFY(fs::exists(m_root / "b"));
        QCOMPARE(fs::file_size(m_root / "b"), grown);
    }

    // Another program saves a song's tags over it: its size can stay the same.
    void a_file_saved_since_at_the_same_size_is_not_deleted() {
        make({"a", "b"});
        const fs::path edited = m_root / "b";
        const std::string edition = bytes_of("edited", fs::file_size(edited));
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"b"_s)}));
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&](const WriteProgress& progress) {
                if (progress.phase == WritePhase::deleting) {
                    const fs::file_time_type seen = fs::last_write_time(edited);
                    std::ofstream(edited, std::ios::binary) << edition;
                    fs::last_write_time(edited, seen + std::chrono::hours{1});
                }
            },
            {});
        QCOMPARE(failed(result).kind, ErrorKind::changed);
        QVERIFY(fs::exists(edited));
        QCOMPARE(on_image::read_file(edited), edition);
    }

    // Another program saves a file under the name of a new one while that is copied.
    void a_copy_replaces_no_file_that_took_its_name_meanwhile() {
        make({"a"});
        Arrangement list = read();
        list.apply(list.add(Incoming{{source("new", megabyte)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const std::string theirs = bytes_of("theirs", small);
        bool saved = false;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&](const WriteProgress& progress) {
                if (progress.phase == WritePhase::copying && !std::exchange(saved, true)) {
                    std::ofstream(m_root / "new", std::ios::binary) << theirs;
                }
            },
            {});
        QCOMPARE(failed(result).kind, ErrorKind::changed);
        QCOMPARE(on_image::read_file(m_root / "new"), theirs);
        QCOMPARE(on_image::listed(m_root), u"a new"_s);
    }

    // A folder that another program made under the name of a new one is that program's.
    void a_new_folder_that_is_there_already_is_a_change() {
        make({"a"});
        Arrangement list = read();
        list.apply(list.add(Incoming{{folder("n"), source("new", small, 0)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [this](const WriteProgress& progress) {
                if (progress.phase == WritePhase::moving) {
                    fs::create_directory(m_root / "n");
                }
            },
            {});
        QCOMPARE(failed(result).kind, ErrorKind::changed);
        QCOMPARE(on_image::listed(m_root), u"a n()"_s);
    }

    void a_folder_that_got_something_is_not_deleted() {
        make({"a", "d/", "d/x"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"d"_s)}));
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [this](const WriteProgress& progress) {
                if (progress.phase == WritePhase::deleting && progress.name == "x") {
                    on_image::make_file(m_root / "d/new", one_byte);
                }
            },
            {});
        QCOMPARE(failed(result).kind, ErrorKind::changed);
        QVERIFY(fs::exists(m_root / "d/new"));
    }

    void stops_between_deletions() {
        make({"a", "b", "c", "d"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"b"_s), find(list, u"c"_s), find(list, u"d"_s)}));
        std::stop_source stop;
        int deleting = 0;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&](const WriteProgress& progress) {
                if (progress.phase == WritePhase::deleting && ++deleting == stop_at_deletion) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        QCOMPARE(failed(result).kind, ErrorKind::cancelled);
        // Only what was marked, the ones before the stop.
        QCOMPARE(on_image::listed(m_root), u"a b"_s);
        const Arrangement kept = list.rebased(read_contents(m_root));
        QVERIFY(write_drive(m_root, kept.seen(), kept.write_plan(), no_report, {}));
        QCOMPARE(on_image::listed(m_root), u"a"_s);
    }

    // A stop during the moves comes at once where nothing waits in a work folder, else once what waits is in its place.
    void stops_between_moves() {
        std::stop_source stop;
        make({"a", "b"});
        const std::uintmax_t size_of_a = fs::file_size(m_root / "a");
        const std::uintmax_t size_of_b = fs::file_size(m_root / "b");
        Arrangement list = read();
        DrivePlan swapped = list.plan();
        swapped[1].name = "b";
        swapped[2].name = "a";
        after_next_rename() = [&stop] { stop.request_stop(); };
        QCOMPARE(failed(write_drive(m_root, list.seen(), swapped, no_report, stop.get_token())).kind, ErrorKind::cancelled);
        QVERIFY(!has_work_folder(m_root));
        QCOMPARE(fs::file_size(m_root / "b"), size_of_a);
        QCOMPARE(fs::file_size(m_root / "a"), size_of_b);
        // Nothing waits here.
        stop = {};
        list = read();
        list.apply(list.rename(find(list, u"b"_s), u"b2"_s));
        list.apply(list.rename(find(list, u"a"_s), u"a2"_s));
        after_next_rename() = [&stop] { stop.request_stop(); };
        QCOMPARE(failed(write_drive(m_root, list.seen(), list.write_plan(), no_report, stop.get_token())).kind,
                 ErrorKind::cancelled);
        const std::set<std::string> renamed{"a2", "b2"};
        QCOMPARE(std::ranges::count_if(names_in(m_root), [&](const std::string& name) { return renamed.contains(name); }), 1);
    }

    // Once a replaced file is gone its copy waits for the name: the other deletions still run, and all copies get theirs.
    void a_stop_between_late_deletions_leaves_no_copy_waiting() {
        make({"a", "b"});
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"a"_s), find(list, u"b"_s)}));
        const std::array copies{source("a", megabyte), source("b", 2 * megabyte)};
        list.apply(list.add(Incoming{{copies[0], copies[1]}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        std::stop_source stop;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&stop](const WriteProgress& progress) {
                if (progress.phase == WritePhase::deleting) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        QCOMPARE(failed(result).kind, ErrorKind::cancelled);
        QVERIFY(!has_work_folder(m_root));
        QCOMPARE(on_image::listed(m_root), u"a b"_s);
        QCOMPARE(fs::file_size(m_root / "a"), megabyte);
        QCOMPARE(fs::file_size(m_root / "b"), 2 * megabyte);
    }

    void stops_between_folders_to_order() {
        make({"d/", "d/b", "d/a", "e/", "e/b", "e/a"});
        Arrangement list = read();
        list.apply(list.sort(top_entry, SortKey::name));
        std::stop_source stop;
        int ordering = 0;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&](const WriteProgress& progress) {
                // The top folder, which is in order, comes before d.
                if (progress.phase == WritePhase::ordering && ++ordering == 2) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        QCOMPARE(failed(result).kind, ErrorKind::cancelled);
        QCOMPARE(on_image::listed(m_root), u"d(a b) e(b a)"_s);
    }

    void refuses_without_a_change() {
        make({"a", "b", "d/"});
        Arrangement list = read();
        const QString before = on_image::listed(m_root);
        list.apply(list.move({2}, top_entry, 0).change);
        const auto refused = [&](const Arrangement& wanted) {
            const auto result = write_drive(m_root, wanted.seen(), wanted.plan(), no_report, {});
            return result ? std::optional<ErrorKind>() : result.error().kind;
        };
        // Changed by another program.
        on_image::make_file(m_root / "other", one_byte);
        QCOMPARE(refused(list), ErrorKind::changed);
        fs::remove(m_root / "other");
        // Two of one name.
        DrivePlan doubled = list.plan();
        doubled[1].name = "B";
        QCOMPARE(failed(write_drive(m_root, list.seen(), doubled, no_report, {})),
             (Error{ErrorKind::same_names, "B"}));
        // An entry left out.
        DrivePlan incomplete = list.plan();
        std::erase(incomplete[0].children, 1);
        QCOMPARE(failed(write_drive(m_root, list.seen(), incomplete, no_report, {})).kind, ErrorKind::stopped);
        // A source that is gone, and one that is no file.
        Arrangement missing = list;
        IncomingEntry gone = source("gone", one_byte);
        fs::remove(gone.path);
        missing.apply(missing.add(Incoming{{gone}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        QCOMPARE(refused(missing), ErrorKind::source_unreadable);
        QCOMPARE(mkfifo(gone.path.c_str(), S_IRUSR | S_IWUSR), 0);
        QCOMPARE(refused(missing), ErrorKind::source_unreadable);
        // Too much.
        struct statvfs system{};
        QCOMPARE(statvfs(m_root.c_str(), &system), 0);
        Arrangement full = list;
        full.apply(full.add(Incoming{{sparse("full", system.f_bavail * system.f_frsize)}, {}}, top_entry, -1,
                            DuplicatePolicy::leave_out));
        QCOMPARE(refused(full), ErrorKind::no_space_for_files);
        Arrangement large = list;
        large.apply(large.add(Incoming{{sparse("large", four_gigabytes)}, {}}, top_entry, -1,
                              DuplicatePolicy::leave_out));
        QCOMPARE(refused(large), is_fat(m_root) ? ErrorKind::file_too_large : ErrorKind::no_space_for_files);
        // FAT holds a file one byte short of 4 GiB: refused here only for want of room on this small drive.
        Arrangement largest = list;
        largest.apply(largest.add(Incoming{{sparse("largest", four_gigabytes - 1)}, {}}, top_entry, -1,
                                  DuplicatePolicy::leave_out));
        QCOMPARE(refused(largest), ErrorKind::no_space_for_files);
        // Another run.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open is one
        const int handle = open(m_root.c_str(), O_RDONLY | O_CLOEXEC);
        QCOMPARE(flock(handle, LOCK_EX), 0);
        QCOMPARE(refused(list), ErrorKind::other_run);
        close(handle);
        QCOMPARE(on_image::listed(m_root), before);
        // A drive that would start a computer.
        DrivePlan bootable = list.plan();
        bootable[1].name = "BOOTMGR";
        QCOMPARE(failed(write_drive(m_root, list.seen(), bootable, no_report, {})),
             (Error{ErrorKind::boot_file, "BOOTMGR"}));
        QCOMPARE(on_image::listed(m_root), before);
        // Folders that only have such a drive's names.
        for (const auto* folder : {"EFI", "EFI/boot", "boot", "boot/grub", "bootmgr"}) {
            fs::create_directory(m_root / folder);
        }
        QVERIFY(read_drive(m_root));
        // A drive that starts a computer.
        on_image::make_file(m_root / "EFI/boot/bootx64.efi", one_byte);
        QCOMPARE(refused(list), ErrorKind::starts_computer);
        QCOMPARE(failed(read_drive(m_root)), (Error{ErrorKind::starts_computer, "EFI/boot/bootx64.efi"}));
        QCOMPARE(failed(read_drive(m_sources.path().toStdString())).kind, ErrorKind::unsupported);
    }

    // What a stop would leave halfway could not be finished.
    void makes_no_boot_file_on_the_way() {
        make({"d/", "d/EFI/", "d/EFI/x.efi", "Music/", "b", "a"});
        Arrangement list = read();
        const auto numbered = [&list](const QString& name) {
            for (const int entry : list.shown_entries()) {
                if (entry != top_entry && list.name(entry) == name) {
                    return entry;
                }
            }
            return no_entry;
        };
        list.apply(list.move({numbered(u"x.efi"_s)}, numbered(u"Music"_s), 0).change);
        const auto folder_after = list.move({numbered(u"EFI"_s)}, top_entry, 0);
        QVERIFY(folder_after.boot_files.empty());
        const DrivePlan file_moved = list.plan();
        list.apply(folder_after.change);
        const QString before = on_image::listed(m_root);
        QCOMPARE(failed(write_drive(m_root, list.seen(), list.plan(), no_report, {})),
             (Error{ErrorKind::boot_file_on_the_way, "x.efi"}));
        QCOMPARE(on_image::listed(m_root), before);
        // One after the other.
        QVERIFY(write_drive(m_root, list.seen(), file_moved, no_report, {}));
        list = read();
        list.apply(list.move({numbered(u"EFI"_s)}, top_entry, 0).change);
        QVERIFY(write_drive(m_root, list.seen(), list.plan(), no_report, {}));
        QCOMPARE(on_image::listed(m_root), u"EFI() d() Music(x.efi) b a"_s);
    }

    // The folder has left the boot place when the file comes.
    void a_file_may_follow_a_folder_out_of_a_boot_place() {
        make({"EFI/", "EFI/song", "Music/", "d/", "d/x.efi"});
        Arrangement list = read();
        const int efi = list.children(top_entry)[0];
        list.apply(list.move({efi}, list.children(top_entry)[1], 0).change);
        list.apply(list.move({list.children(list.children(top_entry)[1])[0]}, efi, 0).change);
        const auto counts = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(counts, counts ? "" : qPrintable(message(counts.error())));
        QCOMPARE(on_image::listed(m_root), u"Music(EFI(x.efi song)) d()"_s);
    }

    void stops_between_files() {
        make({"b", "a"});
        Arrangement list = read();
        list.apply(list.sort(top_entry, SortKey::name));
        list.apply(list.add(Incoming{{source("first", 2 * megabyte), source("second", 2 * megabyte), source("third", 1)},
                                     {}},
                            top_entry, 0, DuplicatePolicy::leave_out));
        std::stop_source stop;
        const auto result = write_drive(
            m_root, list.seen(), list.plan(),
            [&stop](const WriteProgress& progress) {
                if (progress.name == "second" && progress.bytes_done > 2 * megabyte) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        QCOMPARE(failed(result).kind, ErrorKind::cancelled);
        QCOMPARE(on_image::listed(m_root), u"b a first"_s);
        QCOMPARE(fs::file_size(m_root / "first"), 2 * megabyte);
        // The same wishes go on from there.
        const Arrangement kept = list.rebased(read_contents(m_root));
        QCOMPARE(files_to_copy(kept), 2);
        QVERIFY(write_drive(m_root, kept.seen(), kept.plan(), no_report, {}));
        QCOMPARE(on_image::listed(m_root), u"first second third a b"_s);
    }

    void a_source_lost_on_the_way_leaves_whole_files() {
        make({"a"});
        Arrangement list = read();
        const IncomingEntry lost = source("lost", small);
        list.apply(list.add(Incoming{{source("first", megabyte), lost}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        const auto result = write_drive(
            m_root, list.seen(), list.plan(),
            [&lost](const WriteProgress& progress) {
                if (progress.name == "first") {
                    fs::remove(lost.path);
                }
            },
            {});
        QCOMPARE(failed(result), (Error{ErrorKind::source_unreadable, "lost"}));
        QCOMPARE(on_image::listed(m_root), u"a first"_s);
        QVERIFY(!read_contents(m_root).unfinished);
    }

    void finishes_an_interrupted_run() {
        const auto made = make_told_apart({"c", "TIDYSTK1/", "TIDYSTK1/a", "TIDYSTK2/", "TIDYSTK2/b", "TIDYST00/", "TIDYST01/",
                                           "TIDYST01/kept", "d/", "d/TIDYSTK1/", "d/TIDYSTK1/x", "TIDYSTK.TMP"});
        const DriveContents seen = read_contents(m_root);
        QVERIFY(seen.unfinished);
        QCOMPARE(on_image::listed(seen), u"c TIDYST01(kept) d(x) a b"_s);
        const Arrangement list(seen);
        QVERIFY(!list.differs_from_drive());
        QVERIFY(write_drive(m_root, seen, list.plan(), no_report, {}));
        QCOMPARE(on_image::listed(m_root), u"c TIDYST01(kept) d(x) a b"_s);
        QVERIFY(files_on(m_root) == (std::map<std::string, std::string>{{"c", made.at("c")},
                                                                        {"TIDYST01/kept", made.at("TIDYST01/kept")},
                                                                        {"d/x", made.at("d/TIDYSTK1/x")},
                                                                        {"a", made.at("TIDYSTK1/a")},
                                                                        {"b", made.at("TIDYSTK2/b")}}));
        QVERIFY(!read_contents(m_root).unfinished);
        QVERIFY(!fs::exists(m_root / unfinished_copy));
    }

    void finishes_an_interrupted_run_in_a_new_order() {
        const auto made = make_told_apart({"a/", "a/TIDYSTK1/", "a/TIDYSTK1/b/", "a/TIDYSTK1/b/TIDYSTK2/",
                                           "a/TIDYSTK1/b/TIDYSTK2/c", "a/TIDYSTK1/b/d"});
        Arrangement list = read();
        QCOMPARE(on_image::listed(list.seen()), u"a(b(d c))"_s);
        list.apply(list.move({find(list, u"b"_s)}, top_entry, 0).change);
        QVERIFY(write_drive(m_root, list.seen(), list.plan(), no_report, {}));
        QCOMPARE(on_image::listed(m_root), u"b(d c) a()"_s);
        QVERIFY(files_on(m_root) == (std::map<std::string, std::string>{{"b/c", made.at("a/TIDYSTK1/b/TIDYSTK2/c")},
                                                                        {"b/d", made.at("a/TIDYSTK1/b/d")}}));
    }

    // Stopped between the two moves of entries that change places.
    void finishes_an_interrupted_swap() {
        const auto made = make_told_apart({"x/", "y/", "y/a", "y/TIDYSTK1/", "y/TIDYSTK1/a"});
        const Arrangement list = read();
        QCOMPARE(on_image::listed(list.seen()), u"x() y(a a (2))"_s);
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(on_image::listed(m_root), u"x() y(a a (2))"_s);
        QVERIFY(files_on(m_root) == (std::map<std::string, std::string>{{"y/a", made.at("y/a")},
                                                                        {"y/a (2)", made.at("y/TIDYSTK1/a")}}));
    }

    void lists_every_name_the_drive_holds() {
        make({"Strasse", "Straße", "b", "a"});
        Arrangement list = read();
        QCOMPARE(on_image::listed(list.seen()), u"Strasse Straße b a"_s);
        list.apply(list.sort(top_entry, SortKey::name));
        QVERIFY(write_drive(m_root, list.seen(), list.plan(), no_report, {}));
        QCOMPARE(on_image::listed(m_root), u"a b Strasse Straße"_s);
    }

    void names_what_is_damaged_on_the_drive_data() {
        QTest::addColumn<QString>("entry");
        QTest::addColumn<int>("answer");
        QTest::addColumn<ErrorKind>("kind");
        QTest::addColumn<QString>("named");
        // What Linux answered on an exFAT image with half a character in a long name, and on FAT32 and exFAT images
        // where d/e had the place of d on the drive: d/e/e is then d/e, in itself.
        QTest::newRow("name") << u"d/e/x"_s << ENOENT << ErrorKind::damaged_name << u"d/e/x"_s;
        QTest::newRow("folder") << u"d/e/e"_s << ELOOP << ErrorKind::damaged_folder << u"d/e"_s;
        // Boot files are looked for before the reading, down to there.
        QTest::newRow("folder among the boot files") << u"EFI/x/x"_s << ELOOP << ErrorKind::damaged_folder << u"EFI/x"_s;
    }

    void names_what_is_damaged_on_the_drive() {
        QFETCH(const QString, entry);
        QFETCH(const int, answer);
        QFETCH(const ErrorKind, kind);
        QFETCH(const QString, named);
        make({"a", "d/", "d/e/", "d/e/x", "d/e/e/", "EFI/", "EFI/x/", "EFI/x/x/"});
        const fs::path damaged = m_root / entry.toStdString();
        answer_to_lstat() = [&](const fs::path& path) { return path == damaged ? answer : 0; };
        const auto reading = read_drive(m_root);
        answer_to_lstat() = {};
        QCOMPARE(failed(reading), (Error{kind, named.toStdString()}));
    }

    // Setting the order of one folder reads no other, but looks for boot files on the whole drive.
    void sorts_no_folder_beside_a_damaged_one_among_the_boot_files() {
        make({"d/", "d/b", "d/a", "EFI/", "EFI/x/", "EFI/x/x/"});
        answer_to_lstat() = [&](const fs::path& path) { return path == m_root / "EFI/x/x" ? ELOOP : 0; };
        const auto counts = sort_folder(m_root / "d");
        answer_to_lstat() = {};
        QCOMPARE(failed(counts), (Error{ErrorKind::damaged_folder, "EFI/x"}));
        QCOMPARE(on_image::listed(m_root), u"d(b a) EFI(x(x()))"_s);
    }

    // One deleted between the listing and the look at it is no damage: another reading goes through.
    void a_file_deleted_while_the_drive_is_read_is_a_change() {
        // Where no boot file can be, or the search for them would look at it first.
        make({"a", "d/", "d/gone"});
        answer_to_lstat() = [this](const fs::path& path) {
            if (path == m_root / "d/gone") {
                fs::remove(path);
            }
            return 0;
        };
        const auto reading = read_drive(m_root);
        answer_to_lstat() = {};
        QCOMPARE(failed(reading).kind, ErrorKind::changed);
        QCOMPARE(on_image::listed(m_root), u"a d()"_s);
    }

    void a_folder_named_like_the_unfinished_copy_is_the_user_s() {
        make({"TIDYSTK.TMP/", "b", "a"});
        Arrangement list = read();
        QVERIFY(!list.seen().unfinished);
        list.apply(list.sort(top_entry, SortKey::name));
        list.apply(list.add(Incoming{{source("new", 1)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(on_image::listed(m_root), u"new a b TIDYSTK.TMP()"_s);
    }

    // A folder of one of our names that holds a file which is not ours is the user's: listed, kept, and in the way of a copy
    // only where the copies are made.
    void a_folder_of_our_names_that_holds_other_files_is_the_user_s() {
        make({"TIDYSTK3/", "TIDYSTK3/mine", "TIDYSTK4/", "TIDYSTK4/mine", "TIDYSTK5/", "TIDYSTK5/d/", "TIDYSTK5/d/mine", "a"});
        Arrangement list = read();
        QVERIFY(!list.seen().unfinished);
        const QString all = u"TIDYSTK3(mine) TIDYSTK4(mine) TIDYSTK5(d(mine)) a"_s;
        QCOMPARE(on_image::listed(list.seen()), all);
        list.apply(list.add(Incoming{{source("new", small)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QCOMPARE(failed(write_drive(m_root, list.seen(), list.plan(), no_report, {})), (Error{ErrorKind::name_needed, copy_folder}));
        QCOMPARE(read_contents(m_root), list.seen());
        // The rescue folders' names are taken too, so TIDYSTK.TMP stays; the rest is done.
        fs::remove_all(m_root / copy_folder);
        const std::string song = make_twins("song");
        list = read();
        list.apply(list.add(Incoming{{source("new", small)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(on_image::listed(read().seen()), listed(list, top_entry));
        QVERIFY(fs::exists(m_root / unfinished_copy));
        QCOMPARE(on_image::read_file(m_root / "song"), song);
    }

    // The copy folder holds two files at most, the copy and an empty mark. Anything else under their names is the user's.
    void a_copy_folder_that_holds_no_copy_is_the_user_s_data() {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("all");
        QTest::newRow("folder called like the copy") << u"TIDYSTK.TMP/mine"_s << u"b a TIDYSTK3(TIDYSTK.TMP(mine))"_s;
        QTest::newRow("folder called like the mark") << u"TIDYSTK.DAT/mine"_s << u"b a TIDYSTK3(TIDYSTK.DAT(mine))"_s;
        QTest::newRow("file called like the mark") << u"TIDYSTK.DAT"_s << u"b a TIDYSTK3(TIDYSTK.DAT)"_s;
    }

    void a_copy_folder_that_holds_no_copy_is_the_user_s() {
        QFETCH(const QString, name);
        QFETCH(const QString, all);
        make({"b", "a"});
        const fs::path users = m_root / copy_folder / name.toStdString();
        fs::create_directories(users.parent_path());
        on_image::make_file(users, small);
        const auto before = files_on(m_root);
        Arrangement list = read();
        const DriveContents seen = list.seen();
        list.apply(list.sort(top_entry, SortKey::name));
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(files_on(m_root), before);
        QVERIFY(!seen.unfinished);
        QCOMPARE(on_image::listed(seen), all);
        list = read();
        list.apply(list.add(Incoming{{source("new", small)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QCOMPARE(failed(write_drive(m_root, list.seen(), list.plan(), no_report, {})), (Error{ErrorKind::name_needed, copy_folder}));
        QCOMPARE(files_on(m_root), before);
    }

    void a_file_of_the_copy_folder_s_name_stops_a_copy() {
        make({"a", copy_folder});
        Arrangement list = read();
        QCOMPARE(on_image::listed(list.seen()), u"a TIDYSTK3"_s);
        list.apply(list.add(Incoming{{source("new", small)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QCOMPARE(failed(write_drive(m_root, list.seen(), list.plan(), no_report, {})), (Error{ErrorKind::name_needed, copy_folder}));
        QCOMPARE(read_contents(m_root), list.seen());
    }

    // An interrupted run left TIDYSTK4 before it was whole, and the user saved a file there since: no copy of a file of the
    // drive, so the folder is listed and stays until that file is out of it.
    void a_file_saved_among_copies_that_are_not_whole_stays_data() {
        QTest::addColumn<QString>("name");
        QTest::newRow("beside them") << u"mine"_s;
        QTest::newRow("in a folder of theirs") << u"d/mine"_s;
        QTest::newRow("in a folder of its own") << u"e/mine"_s;
        QTest::newRow("larger than the file of its path") << u"d/song"_s;
        QTest::newRow("in a folder called like the unfinished copy") << u"TIDYSTK.TMP/mine"_s;
        QTest::newRow("called like a mark") << u"d/TIDYSTK.DAT"_s;
    }

    void a_file_saved_among_copies_that_are_not_whole_stays() {
        QFETCH(const QString, name);
        make({"b", "a", "d/", "d/song"});
        const RescueFolder left(m_root / rescue_folders.front());
        QVERIFY(left.make());
        left.make_folders_for("d/song");
        fs::copy_file(m_root / "a", left.path() / "a");
        const fs::path users = left.path() / name.toStdString();
        fs::create_directories(users.parent_path());
        fs::remove(users);
        on_image::make_file(users, small);
        const auto before = files_on(m_root);
        Arrangement list = read();
        list.apply(list.sort(top_entry, SortKey::name));
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(files_on(m_root), before);
        QVERIFY(!list.seen().unfinished);
        QVERIFY(find(list, u"TIDYSTK4"_s) != no_entry);
        fs::remove(users);
        QCOMPARE(on_image::listed(m_root), u"a b d(song)"_s);
        list = read();
        QVERIFY(write_drive(m_root, list.seen(), list.plan(), no_report, {}));
        QVERIFY(!fs::exists(left.path()));
    }

    // A folder that was listed stays the user's to the end of the write, also once the deletions leave nothing in it but what
    // could be ours.
    void a_folder_of_our_names_emptied_by_the_write_is_not_ours_yet_data() {
        QTest::addColumn<std::string>("folder");
        QTest::addColumn<QString>("deleted");
        QTest::addColumn<bool>("with_a_copy");
        QTest::newRow("the file in the copy folder") << std::string(copy_folder) << u"mine"_s << false;
        QTest::newRow("the file in a rescue folder") << std::string(rescue_folders.front()) << u"mine"_s << false;
        QTest::newRow("the file beside a copy") << std::string(rescue_folders.front()) << u"mine"_s << true;
        QTest::newRow("the rescue folder") << std::string(rescue_folders.front()) << u"TIDYSTK4"_s << false;
        QTest::newRow("the rescue folder with a copy") << std::string(rescue_folders.front()) << u"TIDYSTK4"_s << true;
    }

    void a_folder_of_our_names_emptied_by_the_write_is_not_ours_yet() {
        QFETCH(const std::string, folder);
        QFETCH(const QString, deleted);
        QFETCH(const bool, with_a_copy);
        make({"b", "a"});
        QVERIFY(RescueFolder(m_root / folder).make());
        on_image::make_file(m_root / folder / "mine", small);
        const std::string song = make_twins("song");
        if (with_a_copy) {
            on_image::make_file(m_root / folder / "song", megabyte);
        }
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, deleted)}));
        list.apply(list.sort(top_entry, SortKey::name));
        const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(on_image::read_file(m_root / "song"), song);
        QVERIFY(!fs::exists(m_root / folder / "mine"));
        QCOMPARE(on_image::listed(m_root), u"a b song"_s);
        // TIDYSTK.TMP stayed where the name of the copy folder was taken.
        list = read();
        QVERIFY(write_drive(m_root, list.seen(), list.plan(), no_report, {}));
        QCOMPARE(files_on(m_root).size(), std::size_t{3});
        QVERIFY(!fs::exists(m_root / folder) && !fs::exists(m_root / unfinished_copy));
    }

    // It may be on the clusters of TIDYSTK.TMP as any other, and comes back to that folder.
    void a_file_saved_among_copies_that_are_not_whole_is_copied_anew() {
        make({"a"});
        const RescueFolder left(m_root / rescue_folders.front());
        QVERIFY(left.make());
        const std::string song = make_twins("TIDYSTK4/mine");
        const Arrangement list = read();
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        QCOMPARE(on_image::listed(m_root), u"a TIDYSTK4(TIDYSTK.DAT mine)"_s);
        QCOMPARE(on_image::read_file(left.path() / "mine"), song);
    }

    // Those are listed at their places, and so is what the user saved there, but for the empty marks.
    void a_file_saved_among_copies_that_are_whole_comes_to_its_place() {
        make({"a", "d/", "d/song", "e/", "e/song"});
        rescue({"d/song", "e/song"});
        fs::remove_all(m_root / "e");
        const fs::path left = m_root / rescue_folders.front();
        for (const char* saved : {"mine", "d/mine", "e/mine"}) {
            on_image::make_file(left / saved, small);
        }
        for (const char* called_like_a_mark : {"d/TIDYSTK.DAT", "e/TIDYSTK.DAT"}) {
            fs::resize_file(left / called_like_a_mark, small);
        }
        const Arrangement list = read();
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QVERIFY(!fs::exists(left));
        for (const char* saved : {"mine", "d/mine", "e/mine", "d/TIDYSTK.DAT", "e/TIDYSTK.DAT"}) {
            QVERIFY2(fs::exists(m_root / saved) && fs::file_size(m_root / saved) == small, saved);
        }
    }

    // The copies that landed on the clusters of TIDYSTK.TMP, full of random bytes, wait beside those that are whole while the
    // old files go: with those gone they are still ours.
    void copies_that_are_not_whole_are_ours_beside_whole_ones() {
        make({"a", "d/"});
        const std::string song = bytes_of("song", small);
        make_filled({{"d/song", song}});
        rescue({"d/song"});
        fs::remove(m_root / "d/song");
        const RescueFolder plug(m_root / rescue_folders.back());
        QVERIFY(plug.make());
        plug.make_folders_for("d/song");
        on_image::make_file(plug.path() / "d/song", small);
        on_image::make_file(plug.path() / unfinished_copy, megabyte);
        const Arrangement list = read();
        QVERIFY(list.seen().unfinished);
        QCOMPARE(on_image::listed(list.seen()), u"a d(song)"_s);
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(files_on(m_root).size(), std::size_t{2});
        QCOMPARE(on_image::read_file(m_root / "d/song"), song);
        QVERIFY(!fs::exists(m_root / rescue_folders.front()) && !fs::exists(m_root / rescue_folders.back()));
    }

    // Nothing of a drive that is mounted in a folder of ours goes, and a write that could not finish does not begin.
    void keeps_what_is_on_another_drive_in_a_folder_of_ours_data() {
        QTest::addColumn<bool>("whole");
        QTest::newRow("not whole") << false;
        QTest::newRow("whole") << true;
    }

    void keeps_what_is_on_another_drive_in_a_folder_of_ours() {
        QFETCH(const bool, whole);
        make({"a", "d/", "d/song"});
        const RescueFolder left(m_root / rescue_folders.front());
        QVERIFY(left.make());
        left.make_folders_for("d/song");
        if (whole) {
            left.mark_whole();
        }
        run_beside_other_drives({"TIDYSTK4/d"}, [&](const Arrangement&) {
            const fs::path theirs = left.path() / "d/theirs";
            on_image::make_file(theirs, small);
            Arrangement list = read();
            list.apply(list.add(Incoming{{source("new", small)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
            const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
            if (!fs::exists(theirs)) {
                return Outcome::lost;
            }
            if (whole ? result || result.error() != Error{ErrorKind::drive_inside_stays, "TIDYSTK4/d"} : !result) {
                return Outcome::other_error;
            }
            // Should a drive be mounted there while a write runs.
            left.remove();
            return fs::exists(theirs) ? Outcome::as_wanted : Outcome::lost;
        });
    }

    void keeps_what_is_on_another_drive_mounted_on_a_folder_of_our_names() {
        make({"a", "TIDYSTK3/", "TIDYSTK4/"});
        run_beside_other_drives({copy_folder, rescue_folders.front()}, [this](const Arrangement&) {
            const fs::path theirs = m_root / copy_folder / unfinished_copy;
            on_image::make_file(theirs, small);
            const Arrangement list = read();
            if (on_image::listed(list.seen()) != u"a TIDYSTK3() TIDYSTK4()"_s) {
                return Outcome::not_listed;
            }
            const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
            if (!fs::exists(theirs)) {
                return Outcome::lost;
            }
            return result ? Outcome::as_wanted : Outcome::other_error;
        });
    }

    // On exFAT a pull amid the writing of a name can leave a part of it that no listing shows, and no call removes the
    // folder it is in: that stays hidden, stops no later write, and is no unfinished work.
    void a_folder_of_ours_that_cannot_be_removed_is_used_again() {
        make({"a"});
        for (const char* stuck : {copy_folder, rescue_folders.front()}) {
            error_of_rmdir() = [stuck](const fs::path& path) { return path.filename() == stuck ? ENOTEMPTY : 0; };
            const std::string name = std::string("beside ") + stuck;
            for (const char* more : {" one", " two"}) {
                const std::string song = make_twins(name + more);
                Arrangement list = read();
                list.apply(list.add(Incoming{{source(name + more + " new", small)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
                const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
                QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
                QVERIFY(fs::exists(m_root / stuck));
                QVERIFY(!fs::exists(m_root / unfinished_copy));
                const DriveContents after = read_contents(m_root);
                QVERIFY(!after.unfinished);
                QVERIFY(whole_rescue_folders(m_root).empty());
                QVERIFY(!on_image::listed(after).contains(QLatin1StringView(stuck).toString() + u'('));
                QCOMPARE(on_image::read_file(m_root / (name + more)), song);
            }
            error_of_rmdir() = {};
            const Arrangement list = read();
            QVERIFY(write_drive(m_root, list.seen(), list.plan(), no_report, {}));
            QVERIFY(!fs::exists(m_root / stuck));
        }
    }

    // A dotless ı folds to the I of TIDYSTK.TMP, but a drive holds both names side by side.
    void a_file_whose_name_only_folds_to_the_unfinished_copy_s_is_the_user_s() {
        make({"t\u0131dystk.tmp", "b", "a"});
        Arrangement list = read();
        QVERIFY(!list.seen().unfinished);
        QCOMPARE(on_image::listed(list.seen()), u"t\u0131dystk.tmp b a"_s);
        list.apply(list.sort(top_entry, SortKey::name));
        list.apply(list.add(Incoming{{source("new", small)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(on_image::listed(m_root), u"new a b t\u0131dystk.tmp"_s);
    }

    void an_unfinished_copy_leaves_its_space() {
        make({"b", "a"});
        fill("TIDYSTK.TMP", 0);
        Arrangement list = read();
        list.apply(list.sort(top_entry, SortKey::name));
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(on_image::listed(m_root), u"a b"_s);
    }

    // A pull under 1.2.4 or before can leave TIDYSTK.TMP on the clusters of a file that got its name already: a file with
    // the same bytes on a cluster gets clusters of its own before TIDYSTK.TMP and its clusters go.
    void a_file_like_the_unfinished_copy_is_copied_anew_before_that_goes() {
        make({"b", "d/", "d/other", "a"});
        const std::string song = make_twins("d/song");
        fs::last_write_time(m_root / "d/other", fs::last_write_time(m_root / "d/song"));
        Arrangement list = read();
        QVERIFY(list.seen().unfinished);
        QCOMPARE(on_image::listed(list.seen()), u"b d(other song) a"_s);
        list.apply(list.sort(top_entry, SortKey::name));
        const auto before = inode_of("d/song");
        const auto other_before = inode_of("d/other");
        const auto time = fs::last_write_time(m_root / "d/song");
        // Into the rescue folder and back.
        constexpr std::uintmax_t total = 2 * megabyte;
        bool unfinished_was_there = false;
        std::uintmax_t most_done = 0;
        const auto result = write_drive(
            m_root, list.seen(), list.plan(),
            [&](const WriteProgress& progress) {
                most_done = std::max(most_done, progress.bytes_done);
                if (progress.phase == WritePhase::copying && progress.name == "song") {
                    unfinished_was_there = unfinished_was_there || fs::exists(m_root / unfinished_copy);
                    QCOMPARE(progress.bytes_total, total);
                }
            },
            {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QVERIFY(unfinished_was_there);
        QCOMPARE(most_done, total);
        QVERIFY(inode_of("d/song") != before);
        QCOMPARE(inode_of("d/other"), other_before);
        QCOMPARE(on_image::read_file(m_root / "d/song"), song);
        QCOMPARE(fs::last_write_time(m_root / "d/song"), time);
        QCOMPARE(names_in(m_root), (Names{"a", "b", "d"}));
        QCOMPARE(on_image::listed(m_root), u"a b d(other song)"_s);
        QVERIFY(!read_contents(m_root).unfinished);
    }

    // Tags edited by another program since change the song's first bytes, its size and its date; the rest of it still lies
    // where TIDYSTK.TMP does.
    void a_song_edited_since_is_copied_anew_too() {
        make({"b"});
        std::string song = make_twins("song");
        const std::string tag = "a longer title than it had";
        song.replace(0, tag.size(), tag);
        song += "and more behind it";
        std::ofstream(m_root / "song", std::ios::binary) << song;
        const auto before = inode_of("song");
        const Arrangement list = read();
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        QCOMPARE(on_image::read_file(m_root / "song"), song);
        // On FAT the first cluster tells, and that is another one than TIDYSTK.TMP's then: writing it anew does not.
        QCOMPARE(inode_of("song") != before, !is_fat(m_root));
    }

    // Once the song is deleted its clusters go to whatever is written next: those files are found by their bytes, whatever
    // they are called.
    void files_that_came_onto_the_clusters_of_a_deleted_song_are_copied_anew() {
        make({"b", "photos/"});
        constexpr std::uintmax_t half = megabyte / 2;
        const std::vector<std::pair<std::string, std::string>> photos{{"photos/one", bytes_of("one", half)},
                                                                      {"photos/two", bytes_of("two", half - small)}};
        make_filled(photos);
        std::ofstream(m_root / unfinished_copy, std::ios::binary) << photos[0].second << photos[1].second;
        const Arrangement list = read();
        const auto before = std::array{inode_of("photos/one"), inode_of("photos/two"), inode_of("b")};
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        for (const auto& [path, bytes] : photos) {
            QCOMPARE(on_image::read_file(m_root / path), bytes);
        }
        QVERIFY(inode_of("photos/one") != before[0]);
        // On FAT TIDYSTK.TMP gives back only what its chain leads to from its first cluster on.
        QCOMPARE(inode_of("photos/two") != before[1], !is_fat(m_root));
        QCOMPARE(inode_of("b"), before[2]);
        QCOMPARE(on_image::listed(m_root), u"b photos(one two)"_s);
    }

    // A folder cannot be copied to other clusters and keep its entries' places: where one lies on those of TIDYSTK.TMP,
    // that stays. One of our own that is gone does not hold it.
    void a_folder_on_the_clusters_of_the_unfinished_copy_keeps_it() {
        make({"a", "b"});
        for (const bool ours : {false, true}) {
            std::ofstream(m_root / unfinished_copy, std::ios::binary) << cluster_of_a_folder(ours ? folder_mark : "PHOTO01.DAT");
            Arrangement list = read();
            QVERIFY(list.seen().unfinished);
            list.apply(ours ? list.sort(top_entry, SortKey::name) : first_to_the_end(list));
            const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
            QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
            QCOMPARE(fs::exists(m_root / unfinished_copy), !ours);
            QCOMPARE(read_contents(m_root).unfinished, !ours);
            QCOMPARE(on_image::listed(read().seen()), ours ? u"a b"_s : u"b a"_s);
        }
    }

    // A file that cannot be read cannot be copied: TIDYSTK.TMP stays, and with it the clusters they may share.
    void an_unreadable_file_keeps_the_unfinished_copy() {
        make({"b", "a"});
        const std::string song = make_twins("song");
        for (const char* unreadable : {"song", unfinished_copy}) {
            Arrangement list = read();
            const bool sorted = on_image::listed(list.seen()) == u"a b song"_s;
            list.apply(sorted ? first_to_the_end(list) : list.sort(top_entry, SortKey::name));
            const auto before = inode_of("song");
            error_of_pread() = [unreadable](const fs::path& path) { return path.filename() == unreadable ? EIO : 0; };
            const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
            error_of_pread() = {};
            QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
            QVERIFY(fs::exists(m_root / unfinished_copy));
            QCOMPARE(inode_of("song"), before);
            QCOMPARE(on_image::read_file(m_root / "song"), song);
            QCOMPARE(on_image::listed(read().seen()), sorted ? u"b song a"_s : u"a b song"_s);
        }
    }

    // One of them may leave the shared clusters free, where the next copy could then come: all are copied before one goes.
    void files_like_the_unfinished_copy_are_all_copied_before_one_goes() {
        make({"b", "d/", "a"});
        const std::string song = make_twins("d/song");
        const std::vector<std::string> twins{"d/song", "d/SONG (2)", "song"};
        for (const std::string& twin : twins | std::views::drop(1)) {
            fs::copy_file(m_root / twins.front(), m_root / twin);
            fs::last_write_time(m_root / twin, fs::last_write_time(m_root / twins.front()));
        }
        // One that the user deletes frees them as well.
        fs::copy_file(m_root / twins.front(), m_root / "gone");
        const auto inodes = [&] {
            std::vector<ino_t> found;
            std::ranges::transform(twins, std::back_inserter(found), [this](const std::string& twin) { return inode_of(twin); });
            return found;
        };
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"gone"_s)}));
        const std::vector<ino_t> before = inodes();
        bool all_were_there = false;
        const auto result = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&](const WriteProgress& progress) {
                if (progress.phase == WritePhase::copying) {
                    QCOMPARE(progress.bytes_total, 2 * twins.size() * megabyte);
                }
                if (progress.phase == WritePhase::copying && fs::exists(m_root / unfinished_copy)) {
                    all_were_there = true;
                    QCOMPARE(inodes(), before);
                    // A run killed here leaves nothing that passes for a file of the user's.
                    QCOMPARE(read_contents(m_root), list.seen());
                }
            },
            {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QVERIFY(all_were_there);
        QCOMPARE(result->entries_deleted, 1);
        QVERIFY(!fs::exists(m_root / "gone"));
        QVERIFY(std::ranges::equal(inodes(), before, std::ranges::not_equal_to()));
        for (const std::string& twin : twins) {
            QCOMPARE(on_image::read_file(m_root / twin), song);
        }
        QVERIFY(!read_contents(m_root).unfinished);
    }

    // Until then TIDYSTK.TMP stays, whatever ends the run.
    void a_stop_while_a_file_is_copied_anew_keeps_the_unfinished_copy() {
        make({"b", "a"});
        const std::string song = make_twins("song");
        Arrangement list = read();
        list.apply(list.sort(top_entry, SortKey::name));
        std::stop_source stop;
        const auto stopped = write_drive(
            m_root, list.seen(), list.plan(),
            [&stop](const WriteProgress& progress) {
                if (progress.phase == WritePhase::copying) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        QCOMPARE(failed(stopped).kind, ErrorKind::cancelled);
        QVERIFY(fs::exists(m_root / unfinished_copy));
        QVERIFY(!fs::exists(m_root / rescue_folders.front()));
        QCOMPARE(on_image::read_file(m_root / "song"), song);
    }

    // On FAT the clusters that TIDYSTK.TMP shared are freed twice, and Linux makes the drive read-only: the write ends there,
    // the song whole in the rescue folder, and the next one finishes.
    void a_drive_that_turns_read_only_as_the_unfinished_copy_goes_ends_the_write() {
        make({"b", "a"});
        const std::string song = make_twins("song");
        Arrangement list = read();
        list.apply(list.sort(top_entry, SortKey::name));
        list.apply(list.add(Incoming{{source("new", small)}, {}}, top_entry, -1, DuplicatePolicy::leave_out));
        read_only_to_statvfs() = [this](const fs::path& path) { return path == m_root && !fs::exists(m_root / unfinished_copy); };
        const auto ended = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        read_only_to_statvfs() = {};
        QCOMPARE(failed(ended).kind, ErrorKind::drive_failed);
        const DriveContents left = read_contents(m_root);
        QVERIFY(left.unfinished);
        QCOMPARE(on_image::listed(left), u"b a song"_s);
        QCOMPARE(on_image::read_file(m_root / rescue_folders.front() / "song"), song);
        const Arrangement kept = list.rebased(left);
        const auto again = write_drive(m_root, kept.seen(), kept.write_plan(), no_report, {});
        QVERIFY2(again, again ? "" : qPrintable(message(again.error())));
        QCOMPARE(on_image::listed(m_root), u"a b song new"_s);
        QCOMPARE(on_image::read_file(m_root / "song"), song);
        QVERIFY(!read_contents(m_root).unfinished);
    }

    // It stays, hidden, where there is no room for copies, and the rest of the write goes on.
    void a_file_to_copy_anew_needs_its_space() {
        make({"b", "a"});
        // Fewer clusters than exFAT may not give, which are free here beside the few.
        constexpr std::uintmax_t song_clusters = 32;
        const std::string song = make_twins("song", song_clusters * space().f_frsize);
        constexpr std::uintmax_t too_few = 8;
        fill("fill", too_few + clusters_not_found(m_root));
        Arrangement list = read();
        list.apply(list.sort(top_entry, SortKey::name));
        const auto before = inode_of("song");
        const auto without = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(without, without ? "" : qPrintable(message(without.error())));
        QVERIFY(fs::exists(m_root / unfinished_copy));
        QCOMPARE(inode_of("song"), before);
        QCOMPARE(on_image::read_file(m_root / "song"), song);
        list = read();
        QVERIFY(list.seen().unfinished);
        QCOMPARE(on_image::listed(list.seen()), u"a b fill song"_s);
        // What is deleted makes room for it.
        list.apply(list.delete_entries({find(list, u"fill"_s)}));
        const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        QCOMPARE(on_image::listed(m_root), u"a b song"_s);
        QCOMPARE(on_image::read_file(m_root / "song"), song);
    }

    // As the song stays where it is, its folder needs no room for an order: a small deletion goes through on a full drive.
    void a_file_not_copied_anew_for_want_of_room_refuses_no_deletion() {
        make({"b", "gone"});
        const std::string song = make_twins("song");
        fill("fill", 0);
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"gone"_s)}));
        const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QVERIFY(fs::exists(m_root / unfinished_copy));
        QCOMPARE(on_image::listed(m_root), u"b song fill"_s);
        QCOMPARE(on_image::read_file(m_root / "song"), song);
    }

    // A song on its clusters that the user deletes goes with it, and is not copied first.
    void a_file_like_the_unfinished_copy_is_deleted_with_it() {
        make({"b", "a"});
        static_cast<void>(make_twins("song"));
        constexpr std::uintmax_t too_few = 8;
        fill("fill", too_few);
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"song"_s)}));
        const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(result->entries_deleted, 1);
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        QCOMPARE(on_image::listed(m_root), u"b a fill"_s);
        QVERIFY(!read_contents(m_root).unfinished);
    }

    // Copies that a killed run left are no files of the user's, and what they take is room for the next ones.
    void copies_left_of_files_copied_anew_go_and_leave_their_space() {
        make({"b", "a", "TIDYSTK4/", "TIDYSTK4/TIDYSTK.DAT", "TIDYSTK3/", "TIDYSTK3/TIDYSTK.DAT"});
        for (const char* folder : {copy_folder, rescue_folders.front()}) {
            fs::resize_file(m_root / folder / folder_mark, 0);
        }
        constexpr std::chrono::years long_ago{26};
        fs::last_write_time(m_root / "TIDYSTK4/TIDYSTK.DAT", fs::file_time_type::clock::now() - long_ago);
        const std::string song = make_twins("song");
        fs::copy_file(m_root / "song", m_root / "TIDYSTK4/song");
        on_image::make_file(m_root / "TIDYSTK3/TIDYSTK.TMP", small);
        constexpr std::uintmax_t too_few = 8;
        fill("fill", too_few + clusters_not_found(m_root));
        Arrangement list = read();
        QCOMPARE(on_image::listed(list.seen()), u"b a song fill"_s);
        list.apply(list.sort(top_entry, SortKey::name));
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        QCOMPARE(on_image::listed(m_root), u"a b fill song"_s);
        QCOMPARE(on_image::read_file(m_root / "song"), song);
        QVERIFY(!read_contents(m_root).unfinished);
    }

    // What a rescue folder holds is listed at its place, whole or not there yet; a file that another program put there
    // stays, and the rescued one is listed beside it.
    void lists_rescued_files_at_their_places() {
        make({"a", "d/", "d/same", "d/other", "TIDYSTK4/", "TIDYSTK4/TIDYSTK.DAT", "TIDYSTK4/d/", "TIDYSTK4/d/TIDYSTK.DAT",
              "TIDYSTK4/d/other", "TIDYSTK4/d/missing", "TIDYSTK4/e/", "TIDYSTK4/e/TIDYSTK.DAT", "TIDYSTK4/e/f"});
        for (const char* mark : {"TIDYSTK4/TIDYSTK.DAT", "TIDYSTK4/d/TIDYSTK.DAT", "TIDYSTK4/e/TIDYSTK.DAT"}) {
            fs::resize_file(m_root / mark, 0);
        }
        fs::copy_file(m_root / "d/same", m_root / "TIDYSTK4/d/same");
        fs::last_write_time(m_root / "TIDYSTK4/d/same", fs::last_write_time(m_root / "d/same"));
        const auto sizes = [this](const char* path) { return fs::file_size(m_root / path); };
        const std::uintmax_t missing = sizes("TIDYSTK4/d/missing");
        const std::uintmax_t rescued = sizes("TIDYSTK4/d/other");
        const std::uintmax_t users = sizes("d/other");
        const Arrangement list = read();
        QVERIFY(list.seen().unfinished);
        QCOMPARE(on_image::listed(list.seen()), u"a d(same other missing other (2)) e(f)"_s);
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(on_image::listed(m_root), u"a d(same other missing other (2)) e(f)"_s);
        QCOMPARE(sizes("d/missing"), missing);
        QCOMPARE(sizes("d/other"), users);
        QCOMPARE(sizes("d/other (2)"), rescued);
        QVERIFY(!read_contents(m_root).unfinished);
    }

    // Interrupted once more: the song comes back where its old clusters are free, and with the bytes they had nothing tells
    // whether it is on those of TIDYSTK.TMP. That stays for the next run, which looks again.
    void a_rescued_file_comes_back_beside_the_unfinished_copy() {
        make({"a"});
        const std::string song = make_twins("song");
        rescue({"song"});
        fs::rename(m_root / "song", m_root / "twin");
        Arrangement list = read();
        QCOMPARE(on_image::listed(list.seen()), u"a twin song"_s);
        const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QVERIFY(fs::exists(m_root / unfinished_copy));
        QCOMPARE(on_image::listed(read().seen()), u"a twin song"_s);
        list = read();
        QVERIFY(write_drive(m_root, list.seen(), list.plan(), no_report, {}));
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        QCOMPARE(on_image::read_file(m_root / "song"), song);
        QCOMPARE(on_image::read_file(m_root / "twin"), song);
        QCOMPARE(on_image::listed(m_root), u"a twin song"_s);
    }

    // What the user deletes makes the room.
    void a_rescued_file_comes_back_where_deletions_make_room() {
        constexpr std::uintmax_t too_few = 8;
        make({"a"});
        const std::string song = bytes_of("song", megabyte);
        make_filled({{"song", song}, {"large", bytes_of("large", 2 * megabyte)}});
        rescue({"song"});
        fs::remove(m_root / "song");
        fill("fill", too_few);
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"large"_s)}));
        const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(on_image::read_file(m_root / "song"), song);
        QCOMPARE(on_image::listed(m_root), u"a fill song"_s);
    }

    // The drive takes both for one name.
    void lists_a_rescued_file_in_a_folder_renamed_to_other_letters() {
        make({"Album/"});
        const std::string song = bytes_of("song", small);
        make_filled({{"Album/song", song}});
        if (!fs::exists(m_root / "ALBUM")) {
            QVERIFY(fs::exists(m_root / "Album/song"));
            return;
        }
        rescue({"Album/song"});
        fs::remove_all(m_root / "Album");
        fs::create_directory(m_root / "album");
        const Arrangement list = read();
        QCOMPARE(on_image::listed(list.seen()), u"album(song)"_s);
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(on_image::listed(m_root), u"album(song)"_s);
        QCOMPARE(on_image::read_file(m_root / "album/song"), song);
    }

    // A bad place in the old file is no reason to list nothing.
    void lists_a_rescued_file_beside_an_unreadable_old_one() {
        make_filled({{"song", bytes_of("song", small)}});
        rescue({"song"});
        error_of_pread() = [this](const fs::path& path) { return path == m_root / "song" ? EIO : 0; };
        const auto reading = read_drive(m_root);
        error_of_pread() = {};
        QVERIFY2(reading, reading ? "" : qPrintable(message(reading.error())));
        QCOMPARE(on_image::listed(reading->contents), u"song song (2)"_s);
    }

    // A recorder without a clock leaves a date that a copy cannot have.
    void a_rescued_file_without_a_date_is_the_same_file() {
        make({"a"});
        static_cast<void>(make_twins("song"));
        const auto undate = [this] {
            constexpr timespec earliest{.tv_sec = start_of_1980, .tv_nsec = 0};
            const std::array times{earliest, earliest};
            QCOMPARE(utimensat(AT_FDCWD, (m_root / "song").c_str(), times.data(), 0), 0);
            undated_to_lstat() = inode_of("song");
        };
        undate();
        Arrangement list = read();
        const IncomingEntry other = source("song", small);
        list.apply(list.delete_entries({find(list, u"song"_s)}));
        list.apply(list.add(Incoming{{other}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        undated_to_lstat() = {};
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(on_image::read_file(m_root / "song"), on_image::read_file(other.path));
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        // Interrupted between the rescue and the removal of the old one.
        undate();
        rescue({"song"});
        const QString after = on_image::listed(read().seen());
        undated_to_lstat() = {};
        QCOMPARE(after, u"song a"_s);
    }

    // On FAT a system in another time zone leaves dates before those of what came first, and TIDYSTK.TMP counts by one
    // cluster, which may be any of a file's.
    void a_file_from_another_time_zone_is_copied_anew() {
        make({"a"});
        struct statvfs system{};
        QCOMPARE(statvfs(m_root.c_str(), &system), 0);
        const std::string photo = bytes_of("photo", megabyte);
        make_filled({{"photo", photo}});
        std::ofstream(m_root / unfinished_copy, std::ios::binary) << photo.substr(3 * system.f_frsize, system.f_frsize);
        fs::last_write_time(m_root / unfinished_copy, fs::file_time_type::clock::now() - std::chrono::years{1});
        const auto before = inode_of("photo");
        constexpr std::int64_t hours_behind = std::int64_t{5} * 60 * 60;
        made_earlier() = [](const fs::path& path) { return path.filename() == "photo" ? hours_behind : 0; };
        const Arrangement list = read();
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        made_earlier() = {};
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        QCOMPARE(on_image::read_file(m_root / "photo"), photo);
        if (is_fat(m_root)) {
            QVERIFY(inode_of("photo") != before);
        }
    }

    // Reading every cluster of a full stick takes minutes, and once the song that TIDYSTK.TMP became is found, nothing else
    // can be on its first cluster.
    void reads_little_of_the_other_files_once_the_song_is_found() {
        make({"a"});
        make_filled({{"other", bytes_of("other", megabyte)}});
        const std::string song = make_twins("song");
        fs::last_write_time(m_root / unfinished_copy, fs::file_time_type::clock::now() - std::chrono::years{1});
        constexpr std::int64_t an_hour = std::int64_t{60} * 60;
        made_earlier() = [](const fs::path& path) { return path.filename() == "other" ? an_hour : 0; };
        int reads = 0;
        error_of_pread() = [&reads](const fs::path& path) {
            reads += path.filename() == "other" ? 1 : 0;
            return 0;
        };
        const Arrangement list = read();
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        error_of_pread() = {};
        made_earlier() = {};
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        // Its first cluster, its last, and elsewhere than on FAT one in each quarter of the length of TIDYSTK.TMP.
        constexpr int most_reads = 6;
        QVERIFY2(reads > 0 && reads <= most_reads, qPrintable(QString::number(reads)));
        // One that came after TIDYSTK.TMP may hold the same song, and on that cluster.
        struct statvfs system{};
        QCOMPARE(statvfs(m_root.c_str(), &system), 0);
        const std::string archive = bytes_of("before", 3 * system.f_frsize) + song;
        make_filled({{"archive", archive}});
        std::ofstream(m_root / unfinished_copy, std::ios::binary) << song;
        const auto before = inode_of("archive");
        const Arrangement again = read();
        QVERIFY(write_drive(m_root, again.seen(), again.plan(), no_report, {}));
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        QVERIFY(inode_of("archive") != before);
        QCOMPARE(on_image::read_file(m_root / "archive"), archive);
    }

    // An entry that waits in a work folder is listed as "song (2)" beside the one that has its name, and comes back so, also when
    // that one is deleted and would make room for a rescue first.
    void a_deletion_beside_a_waiting_twin_leaves_it_its_name() {
        const std::string waiting = bytes_of("waiting", small);
        for (const auto& [has_rescued, has_leftover] : {std::pair{true, false}, std::pair{false, true}, std::pair{true, true}}) {
            on_image::clear(m_root);
            make_filled({{"a", bytes_of("a", small)}, {"other", bytes_of("other", small)}});
            static_cast<void>(make_twins("song"));
            if (!has_leftover) {
                fs::remove(m_root / unfinished_copy);
            }
            if (has_rescued) {
                rescue({"other"});
            }
            make_filled({{"TIDYSTK1/", ""}, {"TIDYSTK1/song", waiting}});
            Arrangement list = read();
            QCOMPARE(on_image::listed(list.seen()), u"a other song song (2)"_s);
            list.apply(list.delete_entries({find(list, u"song"_s)}));
            const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
            QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
            QCOMPARE(on_image::listed(read().seen()), u"a other song (2)"_s);
            QCOMPARE(on_image::read_file(m_root / "song (2)"), waiting);
        }
    }

    // Of a TIDYSTK.TMP that ends early in a cluster only those bytes can be read, and what came to it may be longer.
    void a_few_bytes_of_the_unfinished_copy_tell_too() {
        constexpr std::size_t few = 10;
        struct statvfs system{};
        QCOMPARE(statvfs(m_root.c_str(), &system), 0);
        // On FAT the first cluster is all that counts, so it is the only one here.
        const std::string whole_clusters = is_fat(m_root) ? std::string() : bytes_of("before", system.f_frsize);
        const std::string photo = bytes_of("photo", megabyte);
        for (const std::size_t readable : {few, part_of_a_head}) {
            on_image::clear(m_root);
            make_filled({{"photo", photo}});
            std::ofstream(m_root / unfinished_copy, std::ios::binary) << whole_clusters << photo.substr(0, readable);
            const auto before = inode_of("photo");
            const Arrangement list = read();
            const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
            QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
            QVERIFY(!fs::exists(m_root / unfinished_copy));
            QVERIFY(inode_of("photo") != before);
            QCOMPARE(on_image::read_file(m_root / "photo"), photo);
        }
        std::ofstream(m_root / unfinished_copy, std::ios::binary) << whole_clusters << cluster_of_a_folder("x").substr(0, few);
        const Arrangement list = read();
        QVERIFY(write_drive(m_root, list.seen(), list.plan(), no_report, {}));
        QVERIFY(fs::exists(m_root / unfinished_copy));
    }

    // It is hidden from then on, as an empty folder of that name is taken for ours.
    void a_folder_of_our_names_that_the_plan_empties_stops_nothing() {
        make({"b", "TIDYSTK4/", "TIDYSTK4/mine", "a"});
        Arrangement list = read();
        const int folder = find(list, u"TIDYSTK4"_s);
        list.apply(list.move(list.children(folder), top_entry, 0).change);
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(on_image::listed(read().seen()), u"mine b a"_s);
    }

    // Interrupted while they were rescued on a nearly full drive: what goes first, TIDYSTK.TMP or the old file, makes the
    // room for the rescued one to come back.
    void a_rescued_file_comes_back_where_only_what_goes_first_makes_room() {
        constexpr std::uintmax_t too_few = 8;
        for (const bool unfinished_is_gone : {false, true}) {
            on_image::clear(m_root);
            make({"a", "TIDYSTK4/", "TIDYSTK4/TIDYSTK.DAT"});
            fs::resize_file(m_root / "TIDYSTK4/TIDYSTK.DAT", 0);
            const std::string song = make_twins("song");
            fs::copy_file(m_root / "song", m_root / "TIDYSTK4/song");
            fs::last_write_time(m_root / "TIDYSTK4/song", fs::last_write_time(m_root / "song"));
            fs::remove(m_root / (unfinished_is_gone ? unfinished_copy : "song"));
            fill("fill", too_few + clusters_not_found(m_root));
            const Arrangement list = read();
            QCOMPARE(on_image::listed(list.seen()), unfinished_is_gone ? u"a song fill"_s : u"a fill song"_s);
            const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
            QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
            QCOMPARE(on_image::read_file(m_root / "song"), song);
            QCOMPARE(on_image::listed(m_root), listed(list, top_entry));
        }
    }

    // Killed before each change of the drive in turn while files get clusters of their own, the next run finishes, and a
    // third finds nothing to do: no file is lost, cut or listed twice, and TIDYSTK.TMP is gone.
    void survives_a_kill_while_files_are_copied_anew() {
        constexpr int most_image_runs = 40;
        constexpr std::uintmax_t some_clusters = std::uintmax_t{64} << 10U;
        const std::string deep = bytes_of("deep", small);
        const auto set_up = [&] {
            on_image::clear(m_root);
            make_filled({{"b", bytes_of("b", small)}, {"d/", ""}, {"d/e/", ""}, {"d/e/deep", deep}});
            const std::string song = make_twins("d/song", some_clusters);
            fs::copy_file(m_root / "d/song", m_root / "gone");
            std::ofstream(m_root / "d/e/edited", std::ios::binary) << song << "more";
            Arrangement list = read();
            list.apply(list.delete_entries({find(list, u"gone"_s), find(list, u"b"_s)}));
            return list;
        };
        Arrangement list = set_up();
        std::map<std::string, std::string> wanted = files_on(m_root);
        for (const char* gone : {"gone", "b", unfinished_copy}) {
            QCOMPARE(wanted.erase(gone), std::size_t{1});
        }
        int from_the_rescue_folder = 0;
        int step = 1;
        for (;; ++step) {
            QVERIFY2(step <= most_image_runs, "the plan changes the drive more often than the runs it is bounded to");
            list = set_up();
            const pid_t child = fork();
            if (child == 0) {
                changes_before_the_kill() = step;
                _exit(write_drive(m_root, list.seen(), list.write_plan(), no_report, {}) ? 0 : 1);
            }
            int status = 0;
            QCOMPARE(waitpid(child, &status, 0), child);
            if (WIFEXITED(status)) {
                QCOMPARE(WEXITSTATUS(status), 0);
                break;
            }
            QCOMPARE(WTERMSIG(status), SIGKILL);
            const QString at = u"killed before change %1: "_s.arg(step);
            const auto reading = read_drive(m_root);
            QVERIFY2(reading, qPrintable(at));
            QVERIFY2(!on_image::listed(reading->contents).contains(u"TIDYSTK"_s), qPrintable(at + on_image::listed(reading->contents)));
            for (std::size_t entry = 1; entry < reading->contents.entries.size(); ++entry) {
                from_the_rescue_folder += is_rescued(reading->contents, static_cast<int>(entry)) ? 1 : 0;
            }
            const Arrangement kept = list.rebased(reading->contents);
            const auto result = write_drive(m_root, kept.seen(), kept.write_plan(), no_report, {});
            QVERIFY2(result, qPrintable(at + (result ? QString() : message(result.error()))));
            QVERIFY2(files_on(m_root) == wanted, qPrintable(at + on_image::listed(m_root)));
            const auto after = read_drive(m_root);
            QVERIFY2(after && !after->contents.unfinished, qPrintable(at));
        }
        QVERIFY(from_the_rescue_folder > 0);
        qInfo("%d image runs", step);
    }

    // A TIDYSTK.TMP that stays takes a slot of a FAT16 top folder, which has a fixed number of them.
    void a_sort_leaves_the_unfinished_copy_its_slot_in_a_full_fat16_top_folder() {
        if (!is_fat16()) {
            skip_or_fail_off_fat16();
            return;
        }
        struct stat root_status{};
        QCOMPARE(stat(m_root.c_str(), &root_status), 0);
        const std::uintmax_t root_slots = static_cast<std::uintmax_t>(root_status.st_size) / slot_bytes;
        // What check_fixed_slots counts: slots_of_the_rest, each name's slots and one beside it. A name of 14 characters
        // takes one more, so that these fill the top folder exactly.
        constexpr std::uintmax_t slots_of_a_short_file = 2;
        constexpr std::size_t characters_of_a_name_one_slot_longer = 14;
        const std::uintmax_t left = root_slots - slots_of_the_rest;
        std::vector<std::string> files;
        files.reserve(left / slots_of_a_short_file);
        for (std::uintmax_t number = 0; number < left / slots_of_a_short_file; ++number) {
            files.push_back(std::format("F{}", number));
        }
        if (left % slots_of_a_short_file != 0) {
            files.back() = std::string(characters_of_a_name_one_slot_longer, 'e');
        }
        make(files);
        std::ofstream(m_root / unfinished_copy, std::ios::binary) << cluster_of_a_folder("PHOTO01.DAT");
        Arrangement list = read();
        list.apply(first_to_the_end(list));
        const QString before = on_image::listed(read().seen());
        QCOMPARE(failed(write_drive(m_root, list.seen(), list.plan(), no_report, {})).kind, ErrorKind::too_many_files);
        QCOMPARE(on_image::listed(read().seen()), before);
        QVERIFY(!has_work_folder(m_root));
        // For want of room for the song on its clusters: refused before anything is deleted.
        for (const std::string& name : {files.front(), std::string(unfinished_copy)}) {
            fs::remove(m_root / name);
        }
        static_cast<void>(make_twins(files.front()));
        on_image::make_file(m_root / "GONE", 0);
        fill(files[1], 0);
        list = read();
        list.apply(first_to_the_end(list));
        list.apply(list.delete_entries({find(list, u"GONE"_s)}));
        QCOMPARE(failed(write_drive(m_root, list.seen(), list.write_plan(), no_report, {})).kind, ErrorKind::too_many_files);
        QVERIFY(fs::exists(m_root / "GONE"));
    }

    // It gives back only the clusters it may share with the file copied anew, so it makes no room for what is new.
    void an_unfinished_copy_like_a_file_makes_no_room() {
        make({"a"});
        make_twins("song");
        constexpr std::uintmax_t left_for_the_renewal = megabyte + (std::uintmax_t{256} << 10U);
        struct statvfs system{};
        QCOMPARE(statvfs(m_root.c_str(), &system), 0);
        fill("fill", left_for_the_renewal / system.f_frsize);
        Arrangement list = read();
        list.apply(list.add(Incoming{{source("new", megabyte + megabyte / 2)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        QCOMPARE(failed(write_drive(m_root, list.seen(), list.plan(), no_report, {})).kind, ErrorKind::no_space_for_files);
        QVERIFY(fs::exists(m_root / "TIDYSTK.TMP"));
        QCOMPARE(read_contents(m_root), list.seen());
    }

    // The folder a file leaves is not written anew, so it takes no space.
    void moves_out_of_a_large_folder_on_a_full_drive() {
        constexpr int many = 3000;
        make({"large/", "small/"});
        for (int number = 0; number < many; ++number) {
            on_image::make_file(m_root / "large" / std::format("a name of some length {}", number), 0);
        }
        constexpr std::uintmax_t left_for_small = 8;
        fill("fill", left_for_small + clusters_not_found(m_root));
        Arrangement list = read();
        const int large = find(list, u"large"_s);
        list.apply(list.move({list.children(large).front()}, find(list, u"small"_s), 0).change);
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(list.children(large).size(), std::size_t{many - 1});
        QCOMPARE(on_image::listed(m_root), listed(list, top_entry));
    }

    // Only on a FAT16 drive, whose top folder holds a fixed number of names.
    void fat16_files_leave_a_crowded_top_folder() {
        constexpr int crowd = 300;
        constexpr int leaving = 200;
        make({"d/"});
        if (!is_fat16()) {
            skip_or_fail_off_fat16();
            return;
        }
        for (int number = 0; number < crowd; ++number) {
            on_image::make_file(m_root / std::format("{}.MP3", number), 0);
        }
        Arrangement list = read();
        const std::vector<int> all = list.children(top_entry);
        Arrangement sorted = list;
        sorted.apply(sorted.sort(top_entry, SortKey::name));
        if (sorted.differs_from_drive()) {
            QCOMPARE(failed(write_drive(m_root, sorted.seen(), sorted.plan(), no_report, {})).kind,
                 ErrorKind::too_many_files);
        }
        list.apply(list.move({all.begin() + 1, all.begin() + 1 + leaving}, find(list, u"d"_s), 0).change);
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
        QCOMPARE(on_image::listed(m_root), listed(list, top_entry));
    }

    // A copy into a subfolder still goes through TIDYSTK.TMP in the top folder: on a FAT16 drive whose top folder is
    // full, that one slot is refused as too many files before anything moves, not as a space problem halfway through.
    void a_copy_into_a_subfolder_needs_a_slot_in_a_full_fat16_top_folder() {
        if (!is_fat16()) {
            skip_or_fail_off_fat16();
            return;
        }
        struct stat root_status{};
        QCOMPARE(stat(m_root.c_str(), &root_status), 0);
        const std::uintmax_t root_slots = static_cast<std::uintmax_t>(root_status.st_size) / slot_bytes;
        // A subfolder name of more than 13 characters takes one slot more than a short file, so that the crowd below
        // fills the top folder exactly: what check_fixed_slots counts is slots_of_the_rest, each name's slots and one
        // beside it.
        const std::string subfolder = "dddddddddddddd";
        const std::uintmax_t slots_of_the_subfolder = subfolder.size() / fewest_characters_a_slot + 1 + 1;
        constexpr std::uintmax_t slots_of_a_short_file = 2;
        std::uintmax_t crowd = (root_slots - slots_of_the_rest - slots_of_the_subfolder) / slots_of_a_short_file;
        std::uintmax_t slots_of_the_entries = slots_of_the_rest + slots_of_the_subfolder + slots_of_a_short_file * crowd;
        std::vector<std::string> files;
        // When the count above is one slot short of the top folder's, one file of a longer name takes the place of a
        // short one: more than 13 characters, so its name takes one slot more.
        constexpr std::size_t characters_of_a_name_one_slot_longer = 14;
        if (slots_of_the_entries + 1 <= root_slots) {
            QVERIFY(slots_of_the_entries + slots_of_a_short_file > root_slots);
            files.emplace_back(characters_of_a_name_one_slot_longer, 'e');
            slots_of_the_entries += 1;
            --crowd;
        }
        // The entries fill the top folder exactly, so one more slot, for TIDYSTK.TMP, does not fit.
        QCOMPARE(slots_of_the_entries, root_slots);
        files.reserve(files.size() + crowd);
        for (std::size_t number = 0; number < crowd; ++number) {
            files.push_back(std::format("F{}", number));
        }
        make({subfolder + "/"});
        make(files);
        Arrangement list = read();
        list.apply(list.add(Incoming{{source("new", small)}, {}},
                            find(list, QString::fromStdString(subfolder)), 0, DuplicatePolicy::leave_out));
        const QString before = on_image::listed(m_root);
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QCOMPARE(failed(result).kind, ErrorKind::too_many_files);
        QCOMPARE(on_image::listed(m_root), before);
    }

    void refuses_a_sort_that_would_run_out_of_space() {
        make({"b", "a", "d/", "d/y", "d/x"});
        Arrangement list = read();
        fill("fill", 1);
        list = read();
        const QString before = on_image::listed(list.seen());
        list.apply(list.sort(top_entry, SortKey::name));
        list.apply(list.move({find(list, u"x"_s)}, top_entry, 0).change);
        const auto result = write_drive(m_root, list.seen(), list.plan(), no_report, {});
        QCOMPARE(failed(result).kind, ErrorKind::no_space_to_order);
        QCOMPARE(on_image::listed(m_root), before);
    }

    // A file, not a folder, holds a work folder's name: refused before the first rename, nothing moved.
    void refuses_a_file_that_holds_a_work_folders_name() {
        make({"b", "a"});
        for (const char* work : {first_work_folder, second_work_folder}) {
            on_image::make_file(m_root / work, one_byte);
            const Names before = names_in(m_root);
            QCOMPARE(refused_as({"a", "b"}), (Error{ErrorKind::work_folder_name, work}));
            QCOMPARE(names_in(m_root), before);
            QCOMPARE(fs::file_size(m_root / work), std::uintmax_t{1});
            fs::remove(m_root / work);
        }
    }

    // The same in the folder a replacement parks in: the copy waits there under its name, and a file of the work
    // folder's name is refused as such, not as a change, before anything moves.
    void refuses_a_file_that_holds_a_work_folders_name_where_a_replacement_parks() {
        make({"d/", "d/song"});
        on_image::make_file(m_root / "d" / first_work_folder, one_byte);
        Arrangement list = read();
        list.apply(list.delete_entries({find(list, u"song"_s)}));
        list.apply(list.add(Incoming{{source("song", small)}, {}}, find(list, u"d"_s), 0, DuplicatePolicy::leave_out));
        const QString before = on_image::listed(m_root);
        const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QCOMPARE(failed(result), (Error{ErrorKind::work_folder_name, std::string("d/") + first_work_folder}));
        QCOMPARE(on_image::listed(m_root), before);
    }

    // The plug pass is space-checked before it starts: on the image whose label sits between the files, the first
    // pass leaves a hole, and the free space left is refused for the plugs, with every entry back in the folder.
    void the_plug_pass_is_refused_when_the_space_runs_short() {
        if (m_root.filename().string() != label_between_the_files) {
            // Asked for by name on another image: a failure; in a whole run on one: a skip.
            if (QCoreApplication::arguments().contains(QTest::currentTestFunction())) {
                QFAIL("this test needs the image whose label sits between the files");
            }
            QSKIP("runs on the image whose label sits between the files");
        }
        std::vector<std::string> shorts;
        shorts.reserve(label_slot + shorts_behind_the_label);
        for (std::size_t number = 0; number < label_slot + shorts_behind_the_label; ++number) {
            shorts.push_back(std::format("s{}", number));
        }
        make(shorts);
        make({long_name});
        Names wanted{long_name};
        wanted.insert(wanted.end(), shorts.begin(), shorts.end());
        wanted.emplace_back("fill");
        struct statvfs system{};
        QCOMPARE(statvfs(m_root.c_str(), &system), 0);
        const std::uintmax_t clusters = clusters_to_order(wanted, system.f_frsize);
        fill("fill", clusters + clusters_for_the_first_pass);
        // The check before the first rename passes, the plug pass's one does not.
        struct statvfs left{};
        QCOMPARE(statvfs(m_root.c_str(), &left), 0);
        QVERIFY(left.f_bavail >= clusters);
        QVERIFY(left.f_bavail < clusters + plug_allowance);
        const Names on_drive = names_in(m_root);
        QCOMPARE(refused_as(wanted), (Error{ErrorKind::no_space_to_order, ""}));
        // Every entry is back in the folder, none left in a work folder; the first pass had left a hole.
        Names after = names_in(m_root);
        QVERIFY(after != wanted);
        std::ranges::sort(after);
        Names expected = on_drive;
        std::ranges::sort(expected);
        QCOMPARE(after, expected);
        QVERIFY(!has_work_folder(m_root));
    }

    // The plug pass on a FAT16 top folder: a plug is one 8.3 slot, counted as an extra slot, so a top folder that
    // holds the entries but not the plugs is refused, with every entry back in the folder.
    void the_fat16_plug_check_counts_one_slot_per_plug() {
        if (m_root.filename().string() != label_between_the_files) {
            // Asked for by name on another image: a failure; in a whole run on one: a skip.
            if (QCoreApplication::arguments().contains(QTest::currentTestFunction())) {
                QFAIL("this test needs the image whose label sits between the files");
            }
            QSKIP("runs on the image whose label sits between the files");
        }
        if (!is_fat16()) {
            skip_or_fail_off_fat16();
            return;
        }
        struct stat root_status{};
        QCOMPARE(stat(m_root.c_str(), &root_status), 0);
        const std::uintmax_t root_slots = static_cast<std::uintmax_t>(root_status.st_size) / slot_bytes;
        // What check_fixed_slots counts: the rest beside the files (slots_of_the_rest from set_order.h), and each
        // name's slots plus one beside it.
        constexpr std::uintmax_t slots_of_a_short_file = 2;
        // slots_of(long_name) plus one beside it, as check_fixed_slots counts each name.
        const std::uintmax_t slots_of_the_long_name = long_name.size() / fewest_characters_a_slot + 1 + 1;
        // The entries fit the fixed top folder, the plugs' slots beside them do not.
        constexpr std::size_t crowd_margin = 10;
        const std::size_t crowd = static_cast<std::size_t>(
            (root_slots - plug_allowance - slots_of_the_rest - slots_of_the_long_name) / slots_of_a_short_file) +
            crowd_margin;
        const std::uintmax_t slots_of_the_entries = slots_of_the_rest + slots_of_a_short_file * crowd + slots_of_the_long_name;
        QVERIFY(slots_of_the_entries <= root_slots);
        QVERIFY(slots_of_the_entries + plug_allowance > root_slots);
        std::vector<std::string> files;
        files.reserve(crowd);
        for (std::size_t number = 0; number < crowd; ++number) {
            files.push_back(std::format("F{}", number));
        }
        make(files);
        make({long_name});
        Names wanted{long_name};
        wanted.insert(wanted.end(), files.begin(), files.end());
        const Names on_drive = names_in(m_root);
        QCOMPARE(refused_as(wanted), (Error{ErrorKind::too_many_files, ""}));
        Names after = names_in(m_root);
        QVERIFY(after != wanted);
        std::ranges::sort(after);
        Names expected = on_drive;
        std::ranges::sort(expected);
        QCOMPARE(after, expected);
        QVERIFY(!has_work_folder(m_root));
    }

    // Killed before each change of the drive in turn (a rename, a removal, a chunk of a copy), the next run finishes:
    // no file is lost or cut. The plan moves, renames, copies, deletes, replaces a file and converts a song. In one
    // state the new "r" waits in the work folder beside the old one, listed by the next reading as "r (2)": the list that
    // is carried over knows it for the new one.
    void survives_a_kill() {
        if (!ffmpeg_or_skip()) {
            return;
        }
        // Each takes a drive made anew, a write that is killed and one that finishes; the plan has fewer changes.
        constexpr int most_image_runs = 50;
        // Two chunks of a copy, so that a kill falls within one file.
        constexpr std::uintmax_t two_chunks = megabyte + smaller;
        const std::vector<std::pair<std::string, std::string>> drive{
            {"y/", ""},
            {"y/a", bytes_of("y/a", 1)},
            {"y/c", bytes_of("y/c", 2)},
            {"f", bytes_of("f", 3)},
            {"r", bytes_of("r", 4)},
            {"s.flac", on_image::read_file(audio("song.flac"))},
            {"b", bytes_of("b", 5)}};
        const Incoming incoming{{folder("d"), source("n", small, 0), source("r", two_chunks)}, {}};
        const auto set_up = [&] {
            on_image::clear(m_root);
            make_filled(drive);
            Arrangement list = read();
            list.apply(list.sort(top_entry, SortKey::name));
            list.apply(list.move({find(list, u"b"_s)}, find(list, u"y"_s), 0).change);
            list.apply(list.delete_entries({find(list, u"c"_s), find(list, u"r"_s)}));
            list.apply(list.add(incoming, top_entry, 0, DuplicatePolicy::leave_out));
            list.apply(list.rename(find(list, u"f"_s), u"f2"_s));
            list.apply(list.convert({find(list, u"s.flac"_s)}, AudioFormat::mp3).change);
            return list;
        };
        const auto counting_the_chunks = [](const WriteProgress& progress) {
            if (progress.phase == WritePhase::copying) {
                count_a_change();
            }
        };
        // What the write makes of it when nothing stops it: what every killed one is to end as.
        Arrangement list = set_up();
        const QString wanted = u"d(n) r f2 s.mp3 y(b a)"_s;
        QCOMPARE(listed(list, top_entry), wanted);
        const auto uninterrupted = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
        QVERIFY2(uninterrupted, uninterrupted ? "" : qPrintable(message(uninterrupted.error())));
        QCOMPARE(uninterrupted->songs_converted, 1);
        QCOMPARE(on_image::listed(m_root), wanted);
        const std::map<std::string, std::string> written = files_on(m_root);
        std::map<std::string, std::string> others = written;
        QCOMPARE(others.erase("s.mp3"), std::size_t{1});
        QCOMPARE(read_audio_tags(m_root / "s.mp3")->format, AudioFormat::mp3);
        const std::map<std::string, std::string> expected{{"d/n", bytes_of("n", small)},
                                                          {"r", bytes_of("r", two_chunks)},
                                                          {"f2", bytes_of("f", 3)},
                                                          {"y/a", bytes_of("y/a", 1)},
                                                          {"y/b", bytes_of("b", 5)}};
        QVERIFY(others == expected);
        int step = 1;
        int beside_the_old = 0;
        for (;; ++step) {
            QVERIFY2(step <= most_image_runs, "the plan changes the drive more often than the runs it is bounded to");
            list = set_up();
            const pid_t child = fork();
            if (child == 0) {
                changes_before_the_kill() = step;
                // Plain _exit: a kill amid writing the coverage counts would leave a profile file the report refuses.
                _exit(write_drive(m_root, list.seen(), list.write_plan(), counting_the_chunks, {}) ? 0 : 1);
            }
            int status = 0;
            QCOMPARE(waitpid(child, &status, 0), child);
            if (WIFEXITED(status)) {
                // No change was left to kill it before.
                QCOMPARE(WEXITSTATUS(status), 0);
                break;
            }
            QCOMPARE(WTERMSIG(status), SIGKILL);
            const QString at = u"killed before change %1: "_s.arg(step);
            const bool doubles = fs::exists(m_root / first_work_folder / "r") && fs::exists(m_root / "r");
            beside_the_old += doubles ? 1 : 0;
            const auto reading = read_drive(m_root);
            QVERIFY2(reading, qPrintable(at));
            QCOMPARE(on_image::listed(m_root).contains(u"r (2)"_s), doubles);
            const Arrangement kept = list.rebased(reading->contents);
            const auto result = write_drive(m_root, kept.seen(), kept.write_plan(), no_report, {});
            QVERIFY2(result, qPrintable(at + (result ? QString() : message(result.error()))));
            QVERIFY2(on_image::listed(m_root) == wanted, qPrintable(at + on_image::listed(m_root)));
            QVERIFY2(files_on(m_root) == written, qPrintable(at + u"the files differ"_s));
            QVERIFY(!fs::exists(conversion_cache()));
        }
        // A kill fell while the new copy waited for the old file to go.
        QVERIFY(beside_the_old > 0);
        qInfo("%d image runs", step);
    }

    void makes_any_plan_true() {
        constexpr int rounds = 16;
        std::mt19937 random(seed); // NOLINT(bugprone-random-generator-seed): the same plans each run
        const auto any = [&random](std::size_t count) { return random() % count; };
        make_told_apart({"a/", "a/1", "a/2", "a/b/", "a/b/3", "c/", "c/1", "c/a long name that takes some slots",
                         "1", "2", "another quite long name.mp3", "5", "6"});
        for (int round = 0; round < rounds; ++round) {
            Arrangement list = read();
            constexpr int changes = 6;
            for (int change = 0; change < changes; ++change) {
                std::vector<int> shown = list.shown_entries();
                std::vector<int> folders;
                std::ranges::copy_if(shown, std::back_inserter(folders),
                                     [&list](int entry) { return list.entry(entry).folder; });
                const int target = folders[any(folders.size())];
                const int row = static_cast<int>(any(list.children(target).size() + 1));
                constexpr std::size_t every_fourth = 4;
                if (any(every_fourth) == 0 && round >= rounds - rounds_with_deletions) {
                    list.apply(list.delete_entries({shown[any(shown.size())]}));
                } else if (any(every_fourth) == 0 && round < rounds / 2) {
                    list.apply(list.add(Incoming{{folder("n" + std::to_string(round)), source("m", small, 0), source("l", smaller)},
                                                 {}},
                                        target, row, DuplicatePolicy::keep_both));
                } else {
                    list.apply(list.move({shown[any(shown.size())]}, target, row).change);
                }
            }
            const QString wanted = listed(list, top_entry);
            const std::map<std::string, std::string> contents = wanted_files(list);
            const auto result = write_drive(m_root, list.seen(), list.write_plan(), no_report, {});
            QVERIFY2(result, result ? "" : qPrintable(message(result.error())));
            QCOMPARE(on_image::listed(m_root), wanted);
            QVERIFY(files_on(m_root) == contents);
        }
    }

    // The drive filled from under the write while it copies: refused, and nothing is left halfway.
    void a_full_drive_during_the_copy_is_refused() {
        make({"a"});
        Arrangement list = read();
        constexpr std::uintmax_t big_file_megabytes = 8;
        list.apply(list.add(Incoming{{source("big", big_file_megabytes * megabyte)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        bool filled = false;
        const auto result = write_drive(
            m_root, list.seen(), list.plan(),
            [&filled, this](const WriteProgress& progress) {
                if (!filled && progress.phase == WritePhase::copying && progress.bytes_done > 0) {
                    filled = true;
                    fill("filler", 0);
                }
            },
            {});
        QCOMPARE(failed(result).kind, ErrorKind::no_space_for_files);
        QCOMPARE(on_image::listed(m_root), u"a filler"_s);
        QVERIFY(!fs::exists(m_root / unfinished_copy));
        QVERIFY(!fs::exists(m_root / "big"));
    }

    // Running out of room outside the data's write (here the rename to a long name in a full FAT16 top folder) is
    // still about the files, not about the order.
    void a_full_top_folder_during_the_copy_is_refused_as_no_room_for_files() {
        if (!is_fat16()) {
            skip_or_fail_off_fat16();
            return;
        }
        make({"a"});
        Arrangement list = read();
        constexpr std::size_t characters_of_a_name_of_three_slots = 26;
        const std::string long_new_name(characters_of_a_name_of_three_slots, 'n');
        list.apply(list.add(Incoming{{source(long_new_name, small)}, {}}, top_entry, 0, DuplicatePolicy::leave_out));
        bool filled = false;
        const auto result = write_drive(
            m_root, list.seen(), list.plan(),
            [&filled, this](const WriteProgress& progress) {
                if (!filled && progress.phase == WritePhase::copying && progress.bytes_done > 0) {
                    filled = true;
                    // Every slot of the top folder, until a name is refused.
                    constexpr mode_t file_permissions = 0644;
                    for (int number = 0;
                         mknod((m_root / std::format("Z{}", number)).c_str(), S_IFREG | file_permissions, 0) == 0;
                         ++number) {
                    }
                }
            },
            {});
        QVERIFY(filled);
        QCOMPARE(failed(result).kind, ErrorKind::no_space_for_files);
        QVERIFY(!fs::exists(m_root / unfinished_copy));
    }

    // An entry of a work folder whose name is that of the other work folder cannot come back by its name: reported,
    // not thrown, and it stays where it is.
    void a_work_folders_entry_named_like_the_other_one_is_reported_in_rename_mode() {
        make({"TIDYSTK1/", "TIDYSTK1/TIDYSTK2/", "TIDYSTK2/", "TIDYSTK2/x"});
        Error refusal;
        try {
            bring_back(m_root, {}, TakenName::rename);
        } catch (const Refusal& caught) {
            refusal = caught.error();
        }
        QCOMPARE(refusal, (Error{ErrorKind::name_taken, std::string(first_work_folder) + "/" + second_work_folder}));
        QVERIFY(fs::exists(m_root / "x"));
        QVERIFY(fs::exists(m_root / "TIDYSTK1/TIDYSTK2"));
    }

    // Each rename of an order fails once, on the way into either work folder or back: every entry is in the folder again.
    void a_rename_that_fails_while_an_order_is_set_brings_all_back() {
        const auto made = make_told_apart({"d/", "d/b", "d/a"});
        const auto fails_at = [this](int failing) {
            int renames = 0;
            error_of_rename() = [&](const fs::path&, const fs::path&) { return ++renames == failing ? EIO : 0; };
            bool failed = false;
            try {
                set_order(m_root / "d", {"a", "b"});
            } catch (const std::system_error& error) {
                failed = error.code() == std::errc::io_error;
            }
            error_of_rename() = {};
            return failed;
        };
        // Two entries into the first work folder, into the second and back.
        constexpr int renames_of_the_order = 6;
        for (int failing = 1; failing <= renames_of_the_order; ++failing) {
            QVERIFY2(fails_at(failing), qPrintable(QString::number(failing)));
            QVERIFY2(!has_work_folder(m_root / "d"), qPrintable(QString::number(failing)));
            QVERIFY2(files_on(m_root) == (std::map<std::string, std::string>{{"d/a", made.at("d/a")}, {"d/b", made.at("d/b")}}),
                     qPrintable(QString::number(failing)));
        }
        QVERIFY(!fails_at(renames_of_the_order + 1));
        QCOMPARE(names_in(m_root / "d"), (Names{"a", "b"}));
    }

    // set_order's own read-back, the one tidystick-sort has: a name another program adds while the order is set.
    void a_folder_changed_while_its_order_is_set_is_refused() {
        make({"d/", "d/b", "d/a"});
        after_next_rename() = [this] { on_image::make_file(m_root / "d" / "c", one_byte); };
        bool refused = false;
        try {
            set_order(m_root / "d", {"a", "b"});
        } catch (const Refusal& refusal) {
            refused = refusal.error() == Error{ErrorKind::order_not_set, "d"};
        }
        after_next_rename() = {};
        QVERIFY(refused);
        QVERIFY(fs::exists(m_root / "d" / "a") && fs::exists(m_root / "d" / "b") && fs::exists(m_root / "d" / "c"));
        QVERIFY(!has_work_folder(m_root / "d"));
    }

    // The order read back is not the one wanted: refused as not set.
    void an_order_that_does_not_take_is_refused() {
        make({"d/", "d/b", "d/a", "x"});
        Arrangement list = read();
        list.apply(list.sort(top_entry, SortKey::name));
        // The folders are ordered top first, "d" last: on the last report the top folder is ordered already, and
        // changing it then is what the read-back sees.
        int ordering_reports = 0;
        const auto result = write_drive(
            m_root, list.seen(), list.plan(),
            [this, &ordering_reports](const WriteProgress& progress) {
                if (progress.phase == WritePhase::ordering && ++ordering_reports == 2) {
                    fs::rename(m_root / "x", m_root / "zz");
                }
            },
            {});
        QCOMPARE(failed(result).kind, ErrorKind::order_not_set);
    }

private:
    // What a child found, as its exit status.
    enum class Outcome : std::uint8_t {
        as_wanted, no_namespace, not_listed, not_flagged, marked, mount_left_behind, lost, other_error
    };

    // The error of a call that failed; the test fails when it went through.
    template <typename T>
    [[nodiscard]] static Error failed(const std::expected<T, Error>& result) {
        if (result) {
            QTest::qFail("the call went through", __FILE__, __LINE__);
            return {};
        }
        return result.error();
    }

    // What the drive is to hold once the list is written: every file it wants, at its wanted path, with the content that
    // the file of the drive or of the computer has now.
    [[nodiscard]] std::map<std::string, std::string> wanted_files(const Arrangement& list) const {
        std::map<std::string, std::string> files;
        for (std::size_t number = 0; number < list.plan().size(); ++number) {
            const int entry = static_cast<int>(number);
            const PlannedEntry& planned = list.entry(entry);
            if (planned.folder || planned.deleted) {
                continue;
            }
            fs::path path;
            for (int at = entry; at != top_entry; at = list.entry(at).parent) {
                const fs::path part(list.name(at).toStdString());
                path = path.empty() ? part : part / path;
            }
            const fs::path from = planned.on_drive == no_entry ? planned.source
                                                               : m_root / path_of(list.seen(), planned.on_drive);
            files.emplace(path.string(), on_image::read_file(from));
        }
        return files;
    }

    // Album goes for a new folder of its name, and the large file zz is copied behind it.
    Arrangement with_album_replaced(Arrangement list) {
        list.apply(list.delete_entries({find(list, u"Album"_s)}));
        list.apply(list.add(Incoming{{folder("Album"), source("one", small, 0), folder("in", 0), source("two", smaller, 2),
                                      source("zz", 4 * megabyte)},
                                     {}},
                            top_entry, 1, DuplicatePolicy::leave_out));
        return list;
    }

    // Writes the list, giving back what the write did to the drive.
    [[nodiscard]] std::vector<Call> recorded_write(const Arrangement& list) const {
        std::vector<Call> calls;
        recorded_calls() = &calls;
        const auto counts = write_drive(m_root, list.seen(), list.write_plan(), record_report, {});
        recorded_calls() = nullptr;
        if (!counts) {
            QTest::qFail(qPrintable(message(counts.error())), __FILE__, __LINE__);
        }
        return calls;
    }

    static void record_report(const WriteProgress& progress) {
        if (recorded_calls() != nullptr) {
            recorded_calls()->push_back({.change = Change::report, .path = progress.name, .phase = progress.phase});
        }
    }

    [[nodiscard]] static bool is_the_copy_getting_its_name(const Call& call) {
        return call.change == Change::rename && call.path.filename() == unfinished_copy;
    }

    static bool flushed_between(std::vector<Call>::const_iterator from, std::vector<Call>::const_iterator to) {
        return std::any_of(from, to, [](const Call& call) { return call.change == Change::syncfs; });
    }

    // Each removal is held until its folder is synced, and nothing else changes on the drive before that.
    static void check_off_the_drive_before_free(const std::vector<Call>& calls) {
        int waiting = 0;
        std::set<fs::path> folders;
        for (const Call& call : calls) {
            if (call.change == Change::unlink || call.change == Change::rmdir) {
                ++waiting;
                folders.erase(call.path);
                folders.insert(call.path.parent_path());
            } else if (call.change == Change::fsync && folders.erase(call.path) > 0) {
                QCOMPARE(call.held, waiting);
                waiting = folders.empty() ? 0 : waiting;
            } else if (call.change != Change::report) {
                QVERIFY2(folders.empty(), "the drive changes before the removals are on it");
            }
        }
        QVERIFY(folders.empty());
    }

    // Writes the list and stops while zz is copied; gives back what the write did to the drive.
    [[nodiscard]] std::vector<Call> recorded_until_stopped_at_zz(const Arrangement& list) const {
        std::vector<Call> calls;
        std::stop_source stop;
        recorded_calls() = &calls;
        const auto stopped = write_drive(
            m_root, list.seen(), list.write_plan(),
            [&stop](const WriteProgress& progress) {
                record_report(progress);
                if (progress.phase == WritePhase::copying && progress.name == "zz" && progress.bytes_done > megabyte) {
                    stop.request_stop();
                }
            },
            stop.get_token());
        recorded_calls() = nullptr;
        if (failed(stopped).kind != ErrorKind::cancelled) {
            QTest::qFail("the write ended otherwise than by the stop", __FILE__, __LINE__);
        }
        return calls;
    }

    // What waited in the top folder's work folder went from there, and that folder was synced with it held.
    static void check_waiting_copy_went(const std::vector<Call>& calls, const std::vector<fs::path>& waited, const fs::path& work) {
        const auto synced = std::ranges::find_last_if(calls, [&work](const Call& call) {
            return call.change == Change::fsync && call.path == work && call.held > 0;
        });
        QVERIFY2(!synced.empty(), "the waiting copy's clusters are free before its name is off the drive");
        for (const fs::path& path : waited) {
            QVERIFY2(std::any_of(calls.begin(), synced.begin(), [&path](const Call& call) {
                         return (call.change == Change::unlink || call.change == Change::rmdir) && call.path == path;
                     }), path.c_str());
        }
        check_off_the_drive_before_free(calls);
    }

    // Entries that leave a work folder for the folder it is in are on the drive before anything else changes on it.
    static void check_flushed_after_coming_back(const std::vector<Call>& calls) {
        const auto comes_back = [](const Call& call) {
            const fs::path work = call.path.parent_path();
            return call.change == Change::rename &&
                   (work.filename() == first_work_folder || work.filename() == second_work_folder) &&
                   call.to.parent_path() == work.parent_path();
        };
        int came_back = 0;
        bool waiting = false;
        for (const Call& call : calls) {
            if (comes_back(call)) {
                ++came_back;
                waiting = true;
            } else if (call.change == Change::syncfs) {
                waiting = false;
            } else if (call.change == Change::rename || call.change == Change::unlink || call.change == Change::rmdir) {
                QVERIFY2(!waiting, call.path.c_str());
            }
        }
        QVERIFY(came_back > 0);
        QVERIFY(!waiting);
    }

    [[nodiscard]] Outcome refused_as(const Arrangement& list, const DrivePlan& plan, const Error& wanted) const {
        const auto result = write_drive(m_root, list.seen(), plan, no_report, {});
        return !result && result.error() == wanted ? Outcome::as_wanted : Outcome::other_error;
    }

    // Runs the check in a child with a user and mount namespace of its own, in which a tmpfs is mounted on each folder
    // named, or the file given bound over each file named; skips where no such namespace can be made.
    void run_beside_other_drives(const std::vector<std::string>& places,
                                 const std::function<Outcome(const Arrangement&)>& check,
                                 const fs::path& file_to_bind = {}) {
        const pid_t child = fork();
        if (child == 0) {
            const auto leave = [](Outcome outcome) { leave_child(static_cast<int>(outcome)); };
            const auto own_ids = [](const char* map, unsigned id) { std::ofstream(map) << std::format("{} {} 1", id, id); };
            const uid_t user = getuid();
            const gid_t group = getgid();
            if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0) {
                // Only what says no namespace here skips (no permission, no room for one, no namespaces at all);
                // anything else is a failure.
                constexpr std::array no_namespaces = {EPERM, ENOSPC, EINVAL};
                leave(std::ranges::contains(no_namespaces, errno) ? Outcome::no_namespace : Outcome::other_error);
            }
            std::ofstream("/proc/self/setgroups") << "deny";
            own_ids("/proc/self/uid_map", user);
            own_ids("/proc/self/gid_map", group);
            // A namespace that may not mount (AppArmor's limit on unprivileged ones) skips too; anything else fails.
            const auto may_not_mount = [] { return errno == EPERM || errno == EACCES; };
            if (mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) {
                leave(may_not_mount() ? Outcome::no_namespace : Outcome::other_error);
            }
            for (const std::string& place : places) {
                const fs::path target = m_root / place;
                const int mounted = file_to_bind.empty() ? mount("tmpfs", target.c_str(), "tmpfs", 0, nullptr)
                                                         : mount(file_to_bind.c_str(), target.c_str(), nullptr, MS_BIND, nullptr);
                if (mounted != 0) {
                    leave(may_not_mount() ? Outcome::no_namespace : Outcome::other_error);
                }
            }
            try {
                leave(check(read()));
            } catch (...) {
                leave(Outcome::other_error);
            }
        }
        int status = 0;
        QCOMPARE(waitpid(child, &status, 0), child);
        QVERIFY(WIFEXITED(status));
        if (WEXITSTATUS(status) == static_cast<int>(Outcome::no_namespace)) {
            QSKIP("no user namespace with mounts here");
        }
        QCOMPARE(WEXITSTATUS(status), static_cast<int>(Outcome::as_wanted));
    }

    void make(const std::vector<std::string>& paths) {
        // A size of its own per file, under one cluster (a sector is at least 512 bytes): a test that compares the sizes, or
        // the contents (files_on), sees files that swapped places.
        std::uintmax_t size = 0;
        for (const std::string& path : paths) {
            if (path.ends_with('/')) {
                fs::create_directory(m_root / path.substr(0, path.size() - 1));
            } else {
                on_image::make_file(m_root / path, ++size);
            }
        }
    }

    // The same with bytes of each file's own; gives back what the files hold, by their paths.
    std::map<std::string, std::string> make_told_apart(const std::vector<std::string>& paths) const {
        std::uintmax_t size = 0;
        std::vector<std::pair<std::string, std::string>> entries;
        entries.reserve(paths.size());
        for (const std::string& path : paths) {
            entries.emplace_back(path, path.ends_with('/') ? std::string() : bytes_of(path, ++size));
        }
        make_filled(entries);
        return {entries.begin(), entries.end()};
    }

    // Under whatever name, in a folder of ours too, but not in TIDYSTK.TMP, which no reading lists.
    [[nodiscard]] bool holds_the_content(const std::string& content) const {
        std::map<std::string, std::string> files = files_on(m_root);
        files.erase(unfinished_copy);
        return std::ranges::contains(files | std::views::values, content);
    }

    // Folders (a name that ends in /) and files with the content given, in that order. Closing a written file takes
    // 0.1 s on a FAT drive mounted with flush, so they are all closed at the same time.
    void make_filled(const std::vector<std::pair<std::string, std::string>>& entries) const {
        std::vector<std::ofstream> open;
        open.reserve(entries.size());
        for (const auto& [path, bytes] : entries) {
            if (path.ends_with('/')) {
                fs::create_directory(m_root / path.substr(0, path.size() - 1));
            } else {
                open.emplace_back(m_root / path, std::ios::binary) << bytes << std::flush;
            }
        }
        std::vector<std::jthread> closing;
        closing.reserve(open.size());
        for (std::ofstream& file : open) {
            closing.emplace_back([&file] { file.close(); });
        }
    }

    // A file on the drive and a TIDYSTK.TMP of its content, size and time; gives back the content.
    std::string make_twins(const std::string& path, std::uintmax_t size = megabyte) {
        const fs::path from = source("twin", size).path;
        for (const fs::path& to : {m_root / path, m_root / "TIDYSTK.TMP"}) {
            fs::copy_file(from, to);
            fs::last_write_time(to, fs::last_write_time(from));
        }
        return on_image::read_file(from);
    }

    // As an interrupted run leaves them: whole in the rescue folder, the old ones still in their places.
    void rescue(const std::vector<std::string>& files) const {
        const RescueFolder folder(m_root / rescue_folders.front());
        QVERIFY(folder.make());
        for (const std::string& file : files) {
            folder.make_folders_for(file);
            fs::copy_file(m_root / file, folder.path() / file);
            fs::last_write_time(folder.path() / file, fs::last_write_time(m_root / file));
        }
        folder.mark_whole();
    }

    // The first bytes of a folder on the drive's file system that holds an empty file of that name (fatgen103; exFAT
    // specification, 7), and zeros behind them.
    [[nodiscard]] std::string cluster_of_a_folder(const std::string& name) const {
        constexpr std::size_t head_bytes = 4096;
        std::string bytes;
        const auto slot = [&bytes](const std::string& start) { bytes += start + std::string(slot_bytes - start.size(), '\0'); };
        if (is_fat(m_root)) {
            constexpr std::size_t name_letters = 8;
            const std::size_t dot = name.find('.');
            const auto named = [](std::string words, char attributes) {
                constexpr std::size_t name_bytes = 11;
                words.resize(name_bytes, ' ');
                return words + attributes;
            };
            std::string words = name.substr(0, dot);
            words.resize(name_letters, ' ');
            constexpr char folder_attribute = 0x10;
            constexpr char file_attribute = 0x20;
            slot(named(".", folder_attribute));
            slot(named("..", folder_attribute));
            slot(named(words + name.substr(dot + 1), file_attribute));
        } else {
            slot("\x85\x02");
            slot(std::string("\xc0\x01\x00", 3) + static_cast<char>(name.size()));
            std::string letters("\xc1\x00", 2);
            for (const char letter : name) {
                letters += letter;
                letters += '\0';
            }
            slot(letters);
        }
        bytes.resize(head_bytes, '\0');
        return bytes;
    }

    [[nodiscard]] ino_t inode_of(const std::string& path) const {
        struct stat status{};
        if (stat((m_root / path).c_str(), &status) != 0) {
            QTest::qFail("stat of a file of the drive failed", __FILE__, __LINE__);
        }
        return status.st_ino;
    }

    [[nodiscard]] struct statvfs space() const {
        struct statvfs system{};
        if (statvfs(m_root.c_str(), &system) != 0) {
            QTest::qFail("statvfs of the drive failed", __FILE__, __LINE__);
        }
        return system;
    }

    // What is done to a drive with little room: files that come, files that go, and a move in the folder d.
    struct Crowded {
        Incoming incoming;
        QStringList deleted;
        bool reorders = false;
    };

    // Makes the files of the plan that are on the drive before.
    [[nodiscard]] Crowded make_crowded(const QString& plan) {
        constexpr int many = 12;
        constexpr std::size_t digits = 2;
        constexpr std::uintmax_t clusters_of_the_old = 20;
        constexpr std::uintmax_t clusters_of_the_new = 30;
        const std::uintmax_t cluster = space().f_frsize;
        const auto numbered = [digits](const std::string& start) {
            Names names;
            for (int number = 0; number < many; ++number) {
                names.push_back(std::format("{}{:0{}}", start, number, digits));
            }
            return names;
        };
        if (plan == u"small files"_s) {
            Incoming incoming;
            for (const std::string& name : numbered("small")) {
                incoming.entries.push_back(source(name, one_byte));
            }
            return {.incoming = incoming};
        }
        if (plan == u"a new folder"_s) {
            return {.incoming = {{folder("album"), source("song", one_byte, 0), folder("empty")}, {}}};
        }
        if (plan == u"an order alone"_s || plan == u"a folder left out of order"_s || plan.endsWith(u"in a folder"_s)) {
            fs::create_directory(m_root / "d");
            for (const std::string& name : numbered(std::string(longest_name - digits, 'n'))) {
                on_image::make_file(m_root / "d" / name, 0);
            }
        }
        if (plan == u"an order alone"_s) {
            return {.reorders = true};
        }
        if (plan == u"an unfinished copy like a file in a folder"_s) {
            static_cast<void>(make_twins("d/song", clusters_of_the_old * cluster));
            on_image::make_file(m_root / "gone", one_byte);
            return {.deleted = {u"gone"_s}};
        }
        if (plan == u"a rescued file"_s || plan == u"a rescued file and its old one"_s) {
            make_rescued(clusters_of_the_new * cluster);
            if (plan == u"a rescued file"_s) {
                fs::remove(m_root / "song");
            }
            return {};
        }
        Crowded crowded{.incoming = {{source("new", clusters_of_the_new * cluster)}, {}}};
        if (plan == u"a rescued file and new ones"_s) {
            // More than all that the new one takes.
            make_rescued(2 * clusters_of_the_new * cluster);
            fs::remove(m_root / "song");
        } else if (plan == u"an unfinished copy"_s) {
            std::ofstream(m_root / unfinished_copy, std::ios::binary) << bytes_of("unfinished", clusters_of_the_old * cluster);
        } else if (plan == u"an unfinished copy like a file"_s) {
            static_cast<void>(make_twins("song", clusters_of_the_old * cluster));
        } else if (plan == u"a folder left out of order"_s) {
            fs::create_directory(m_root / "d" / first_work_folder);
        } else if (plan == u"small files deleted"_s) {
            for (const std::string& name : numbered("small")) {
                on_image::make_file(m_root / name, one_byte);
                crowded.deleted.append(QString::fromStdString(name));
            }
        } else if (plan == u"a file replaced"_s) {
            on_image::make_file(m_root / "new", clusters_of_the_old * cluster);
            crowded.deleted.append(u"new"_s);
        } else {
            fs::create_directory(m_root / copy_folder);
            on_image::make_file(m_root / copy_folder / unfinished_copy, clusters_of_the_old * cluster);
        }
        return crowded;
    }

    void make_rescued(std::uintmax_t size) const {
        make_filled({{"song", bytes_of("song", size)}});
        rescue({"song"});
    }

    // The same without writing, by a file made anew each time: one that is cut shorter at the end of an exFAT drive gives
    // back clusters that Linux 7.0 counts as free and does not find.
    void leave_free(const std::string& name, std::uintmax_t clusters_left) const {
        fs::remove(m_root / name);
        on_image::make_file(m_root / name, bytes_free_but_for(clusters_left));
    }

    // What the window says of the space of this drive with the list.
    [[nodiscard]] QString text_of_the_space(const Arrangement& list) const {
        const struct statvfs system = space();
        Drive drive;
        drive.part_size = static_cast<qint64>(system.f_blocks) * static_cast<qint64>(system.f_frsize);
        drive.free_space = {.bytes = static_cast<qint64>(system.f_bavail) * static_cast<qint64>(system.f_frsize),
                            .cluster_bytes = static_cast<qint64>(system.f_frsize)};
        Leftovers leftovers = leftovers_on(m_root, list.seen());
        if (leftovers.unfinished_copy) {
            LeftoverCopy copy(m_root);
            compare_with_files(leftovers, copy, list.seen(), {});
        }
        return MainWindow::space_text(drive, list.room({}, leftovers, system.f_frsize));
    }

    // Takes the free space but for some clusters.
    void fill(const std::string& name, std::uintmax_t clusters_left) const {
        std::ofstream(m_root / name, std::ios::binary) << std::string(bytes_free_but_for(clusters_left), 'x');
    }

    [[nodiscard]] std::uintmax_t bytes_free_but_for(std::uintmax_t clusters_left) const {
        const struct statvfs system = space();
        if (system.f_bavail < clusters_left) {
            QTest::qFail("the drive holds fewer clusters than to leave", __FILE__, __LINE__);
            return 0;
        }
        return (system.f_bavail - clusters_left) * system.f_frsize;
    }

    // A FAT16 drive has fewer than 65525 clusters.
    [[nodiscard]] bool is_fat16() const {
        constexpr fsblkcnt_t fewest_fat32_clusters = 65525;
        struct statvfs system{};
        if (statvfs(m_root.c_str(), &system) != 0) {
            QTest::qFail("statvfs of the drive failed", __FILE__, __LINE__);
            return false;
        }
        return is_fat(m_root) && system.f_blocks < fewest_fat32_clusters;
    }

    // Asked for by name on another image: a failure; in a whole run on one: a skip.
    void skip_or_fail_off_fat16() const {
        if (QCoreApplication::arguments().contains(QTest::currentTestFunction())) {
            QTest::qFail("this test needs a FAT16 image", __FILE__, __LINE__);
            return;
        }
        QTest::qSkip("runs on a FAT16 image", __FILE__, __LINE__);
    }

    [[nodiscard]] Arrangement read() const { return Arrangement(read_contents(m_root)); }

    // A skip from a helper ends only the helper: the test returns on false.
    [[nodiscard]] static bool ffmpeg_or_skip() {
        if (!can_convert()) {
            QTest::qSkip("ffmpeg is not installed", __FILE__, __LINE__);
            return false;
        }
        return true;
    }

    static fs::path audio(const std::string& name) { return fs::path(TIDYSTICK_TESTS "/audio") / name; }

    // A song of tests/audio, copied to the computer's folder the test adds from.
    IncomingEntry real_source(const std::string& name) {
        IncomingEntry entry = sparse(name, 0);
        fs::copy_file(audio(name), entry.path, fs::copy_options::overwrite_existing);
        entry.size = fs::file_size(entry.path);
        struct stat status{};
        stat(entry.path.c_str(), &status);
        entry.modified = status.st_mtim.tv_sec;
        return entry;
    }

    // A tone of CD quality, by ffmpeg.
    IncomingEntry made_wav(const std::string& name, int seconds) {
        IncomingEntry entry = sparse(name, 0);
        fs::remove(entry.path);
        QProcess ffmpeg;
        ffmpeg.start(u"ffmpeg"_s, {u"-v"_s, u"error"_s, u"-f"_s, u"lavfi"_s, u"-i"_s,
                                   u"sine=f=440:r=44100:d=%1"_s.arg(seconds), u"-ac"_s, u"2"_s, u"-c:a"_s, u"pcm_s16le"_s,
                                   QString::fromStdString(entry.path.string())});
        ffmpeg.waitForFinished();
        entry.size = fs::file_size(entry.path);
        struct stat status{};
        stat(entry.path.c_str(), &status);
        entry.modified = status.st_mtim.tv_sec;
        return entry;
    }

    // What set_order refuses with; a run that went through comes back as a default Error, which matches no refusal.
    [[nodiscard]] Error refused_as(const Names& wanted) {
        try {
            set_order(m_root, wanted);
        } catch (const Refusal& refusal) {
            return refusal.error();
        }
        return {};
    }

    static int find(const Arrangement& list, const QString& name) {
        const std::vector<int> shown = list.shown_entries();
        const auto found = std::ranges::find_if(shown, [&](int entry) { return list.name(entry) == name; });
        return found == shown.end() ? no_entry : *found;
    }

    // NOLINTNEXTLINE(misc-no-recursion): as deep as the test's folders
    static QString listed(const Arrangement& list, int folder) {
        QStringList names;
        for (const int child : list.children(folder)) {
            if (!list.is_deleted(child)) {
                names.append(list.name(child) +
                             (list.entry(child).folder ? u"(%1)"_s.arg(listed(list, child)) : QString()));
            }
        }
        return names.join(u' ');
    }

    IncomingEntry source(const std::string& name, std::uintmax_t size, int parent = -1) {
        IncomingEntry entry = sparse(name, 0, parent);
        std::ofstream(entry.path, std::ios::binary | std::ios::trunc) << bytes_of(name, size);
        entry.size = size;
        struct stat status{};
        stat(entry.path.c_str(), &status);
        entry.modified = status.st_mtim.tv_sec;
        return entry;
    }

    IncomingEntry sparse(const std::string& name, std::uintmax_t size, int parent = -1) {
        const fs::path path = m_sources.filePath(QString::fromStdString(name)).toStdString();
        fs::remove(path);
        on_image::make_file(path, size);
        return {.name = QString::fromStdString(name), .folder = false, .path = path, .size = size, .parent = parent};
    }

    static IncomingEntry folder(const std::string& name, int parent = -1) {
        return {.name = QString::fromStdString(name), .folder = true, .parent = parent};
    }

    fs::path m_root;
    QTemporaryDir m_sources;
    QTemporaryDir m_cache;
};

} // namespace

namespace {

fs::path path_of_open(int file) {
    std::error_code unknown;
    return fs::read_symlink("/proc/self/fd/" + std::to_string(file), unknown);
}

} // namespace

namespace {

// Whether the test has the flush fail; errno then says how.
bool flush_fails(std::string_view call, int file) {
    const int error = error_of_flush() ? error_of_flush()(call, path_of_open(file)) : 0;
    if (error != 0) {
        errno = error;
    }
    return error != 0;
}

} // namespace

// Fakes that record the flushes and changes of the drive the write makes, linked over the real calls with --wrap
// (CMakeLists.txt), so that a test can see which came first and kill the process before a counted change. The calls
// inside the standard library (fs::remove, fs::create_directory, fs::rename) are not seen.
// NOLINTNEXTLINE(bugprone-reserved-identifier): the names --wrap links over
extern "C" int __real_fsync(int file);
// NOLINTNEXTLINE(bugprone-reserved-identifier): the names --wrap links over
extern "C" int __real_syncfs(int file);
// NOLINTNEXTLINE(bugprone-reserved-identifier): the names --wrap links over
extern "C" int __real_unlink(const char* path);
// NOLINTNEXTLINE(bugprone-reserved-identifier): the names --wrap links over
extern "C" int __real_rmdir(const char* path);
// NOLINTNEXTLINE(bugprone-reserved-identifier): the names --wrap links over
extern "C" int __real_renameat2(int old_dir, const char* old_path, int new_dir, const char* new_path,
                                unsigned int flags);

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __wrap_fsync(int file) {
    if (recorded_calls() != nullptr) {
        struct stat status{};
        const bool regular = fstat(file, &status) == 0 && S_ISREG(status.st_mode);
        recorded_calls()->push_back({.change = Change::fsync,
                                     .path = path_of_open(file),
                                     .size = regular ? static_cast<std::uintmax_t>(status.st_size) : 0,
                                     .held = static_cast<int>(removed_and_held().size())});
    }
    if (flush_fails("fsync", file)) {
        return -1;
    }
    return __real_fsync(file);
}

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __wrap_syncfs(int file) {
    if (recorded_calls() != nullptr) {
        recorded_calls()->push_back({.change = Change::syncfs, .path = path_of_open(file)});
    }
    if (before_syncfs()) {
        before_syncfs()();
    }
    if (flush_fails("syncfs", file)) {
        return -1;
    }
    return __real_syncfs(file);
}

// NOLINTNEXTLINE(bugprone-reserved-identifier): the names --wrap links over
extern "C" int __real_close(int file);

// Only of a file that was opened to be written: what the close of another says is no matter.
// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __wrap_close(int file) {
    bool fails = false;
    if (error_of_flush()) {
        struct stat status{};
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fcntl is one
        const int flags = fcntl(file, F_GETFL);
        const bool written = flags >= 0 && (flags & (O_ACCMODE | O_PATH)) == O_WRONLY && fstat(file, &status) == 0 &&
                             S_ISREG(status.st_mode);
        fails = written && flush_fails("close", file);
    }
    const int saved = errno;
    // It is closed all the same.
    const int answer = __real_close(file);
    if (fails) {
        errno = saved;
    }
    return fails ? -1 : answer;
}

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __wrap_unlink(const char* path) {
    count_a_change();
    if (recorded_calls() != nullptr) {
        recorded_calls()->push_back({.change = Change::unlink, .path = path});
    }
    return __real_unlink(path);
}

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __wrap_rmdir(const char* path) {
    count_a_change();
    if (recorded_calls() != nullptr) {
        recorded_calls()->push_back({.change = Change::rmdir, .path = path});
    }
    if (const int error = error_of_rmdir() ? error_of_rmdir()(path) : 0; error != 0) {
        errno = error;
        return -1;
    }
    return __real_rmdir(path);
}

// NOLINTNEXTLINE(bugprone-reserved-identifier): the names --wrap links over
extern "C" int __real_mkdir(const char* path, mode_t mode);

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __wrap_mkdir(const char* path, mode_t mode) {
    count_a_change();
    if (recorded_calls() != nullptr) {
        recorded_calls()->push_back({.change = Change::mkdir, .path = path});
    }
    return __real_mkdir(path, mode);
}

// NOLINTNEXTLINE(bugprone-reserved-identifier): the names --wrap links over
extern "C" ssize_t __real_pread(int file, void* into, size_t count, off_t from);
// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __real_statx(int dir, const char* path, int flags, unsigned int mask, struct statx* into);

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" ssize_t __wrap_pread(int file, void* into, size_t count, off_t from) {
    if (const int error = error_of_pread() ? error_of_pread()(path_of_open(file)) : 0; error != 0) {
        errno = error;
        return -1;
    }
    return __real_pread(file, into, count, from);
}

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __wrap_statx(int dir, const char* path, int flags, unsigned int mask, struct statx* into) {
    const int answer = __real_statx(dir, path, flags, mask, into);
    if (answer == 0 && made_earlier()) {
        into->stx_btime.tv_sec -= made_earlier()(path);
        into->stx_mtime.tv_sec -= made_earlier()(path);
    }
    return answer;
}

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __wrap_renameat2(int old_dir, const char* old_path, int new_dir, const char* new_path,
                                unsigned int flags) {
    count_a_change();
    if (recorded_calls() != nullptr) {
        recorded_calls()->push_back({.change = Change::rename, .path = old_path, .to = new_path});
    }
    if (const int error = error_of_rename() ? error_of_rename()(old_path, new_path) : 0; error != 0) {
        errno = error;
        return -1;
    }
    const int renamed = __real_renameat2(old_dir, old_path, new_dir, new_path, flags);
    if (const std::function<void()> action = std::exchange(after_next_rename(), {})) {
        const int saved = errno;
        action();
        errno = saved;
    }
    return renamed;
}

// NOLINTNEXTLINE(bugprone-reserved-identifier): the names --wrap links over
extern "C" int __real_statvfs(const char* path, struct statvfs* system);

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __wrap_statvfs(const char* path, struct statvfs* system) {
    const int answer = __real_statvfs(path, system);
    if (free_on_this_computer() && std::string_view(path).starts_with(conversion_cache().string())) {
        system->f_bavail = *free_on_this_computer() / system->f_frsize;
    }
    if (read_only_to_statvfs() && read_only_to_statvfs()(path)) {
        system->f_flag |= ST_RDONLY;
    }
    return answer;
}

// The names --wrap links over: tidystick::read_sound_length, as GCC and Clang mangle it.
std::optional<std::chrono::milliseconds> real_read_sound_length(const fs::path& file, const std::stop_token& stop) asm(
    "__real__ZN9tidystick17read_sound_lengthERKNSt10filesystem7__cxx114pathERKSt10stop_token");
// NOLINTNEXTLINE(misc-use-internal-linkage): the linker finds it by its name
std::optional<std::chrono::milliseconds> held_read_sound_length(const fs::path& file, const std::stop_token& stop) asm(
    "__wrap__ZN9tidystick17read_sound_lengthERKNSt10filesystem7__cxx114pathERKSt10stop_token");

std::optional<std::chrono::milliseconds> held_read_sound_length(const fs::path& file, const std::stop_token& stop) {
    if (const std::function<void()> action = std::exchange(before_next_sound_length(), {})) {
        action();
    }
    return real_read_sound_length(file, stop);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        return EXIT_FAILURE;
    }
    const QCoreApplication application(argc, argv);
    const std::span arguments(argv, static_cast<std::size_t>(argc));
    WriteDriveTest test(arguments[1]);
    // Qt Test gets the others.
    arguments[1] = arguments[0];
    return QTest::qExec(&test, argc - 1, &arguments[1]);
}

#include "write_drive_test.moc"
