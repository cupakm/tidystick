// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the details window counts on a drive's contents, on contents built by hand.
#include "drive_contents.h"
#include "drive_report.h"

#include <QDir>
#include <QMap>
#include <QTemporaryDir>
#include <QScopeGuard>
#include <QTest>

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <tuple>

#include <unistd.h>

using namespace Qt::StringLiterals;
using namespace tidystick;

namespace {

constexpr std::uintmax_t song_size = 4'000;
constexpr std::uintmax_t picture_size = 700;

// A drive from lines such as "album/", "album/2.mp3", in the order the directory holds them; a folder comes before what
// is in it.
DriveContents drive(const QStringList& paths, std::uintmax_t size = song_size) {
    DriveContents contents;
    contents.entries.push_back({.folder = true});
    QMap<QString, int> folders{{QString(), top_entry}};
    for (const QString& line : paths) {
        const bool folder = line.endsWith(u'/');
        const QString path = folder ? line.chopped(1) : line;
        const qsizetype slash = path.lastIndexOf(u'/');
        const int parent = folders.value(slash < 0 ? QString() : path.first(slash));
        const auto number = static_cast<int>(contents.entries.size());
        contents.entries.push_back({.name = path.sliced(slash + 1).toStdString(),
                                    .folder = folder,
                                    .size = folder ? 0 : size,
                                    .parent = parent});
        contents.entries[static_cast<std::size_t>(parent)].children.push_back(number);
        if (folder) {
            folders.insert(path, number);
        }
    }
    return contents;
}

class DriveReportTest : public QObject {
    Q_OBJECT

private slots:
    void an_empty_drive();
    void counts_by_ending();
    void a_name_without_an_ending();
    void the_trash_counts_apart();
    void the_order_of_each_folder();
    void the_fewest_entries_to_move();
    void numbers_come_in_their_order();
    void a_folder_nobody_may_list();
    void the_top_folder_nobody_may_list();
};

void DriveReportTest::an_empty_drive() {
    const ContentsReport report = report_on(drive({}));
    QCOMPARE(report.files, 0);
    QCOMPARE(report.folders, 0);
    QCOMPARE(report.bytes, std::uintmax_t{0});
    QVERIFY(report.types.empty());
    QVERIFY(report.trash.empty());
    QCOMPARE(report.ordered_folders, 0);
    QVERIFY(report.unordered.empty());
    QCOMPARE(report_on({}), ContentsReport());
}

void DriveReportTest::counts_by_ending() {
    DriveContents contents = drive({u"a/"_s, u"a/1.MP3"_s, u"a/2.mp3"_s, u"cover.jpg"_s, u"notes.txt"_s});
    const auto cover = std::ranges::find_if(contents.entries, [](const DriveEntry& entry) { return entry.name == "cover.jpg"; });
    QVERIFY(cover != contents.entries.end());
    cover->size = picture_size;
    const ContentsReport report = report_on(contents);
    QCOMPARE(report.files, 4);
    QCOMPARE(report.folders, 1);
    QCOMPARE(report.bytes, 3 * song_size + picture_size);
    // The most bytes first, the ending in lower case.
    QCOMPARE(report.types.size(), std::size_t{3});
    QCOMPARE(report.types[0], (FileType{u"mp3"_s, 2, 2 * song_size}));
    QCOMPARE(report.types[1], (FileType{u"txt"_s, 1, song_size}));
    QCOMPARE(report.types[2], (FileType{u"jpg"_s, 1, picture_size}));
}

void DriveReportTest::a_name_without_an_ending() {
    const ContentsReport report = report_on(drive({u"README"_s, u".hidden"_s, u"archive."_s}));
    // A name that only starts with a dot has none, and a dot at the end leaves it empty.
    QCOMPARE(report.types.size(), std::size_t{1});
    QCOMPARE(report.types[0].ending, QString());
    QCOMPARE(report.types[0].files, 3);
}

void DriveReportTest::the_trash_counts_apart() {
    const ContentsReport report = report_on(
        drive({u"b.mp3"_s, u".Trash-1000/"_s, u".Trash-1000/z.mp3"_s, u".Trash-1000/sub/"_s, u".Trash-1000/sub/y.mp3"_s,
               u"a.mp3"_s, u".Trash/"_s, u"sub/"_s, u"sub/.Trash/"_s, u"sub/.Trash/c.mp3"_s}));
    // Only a folder of the top folder is trash.
    QCOMPARE(report.files, 3);
    QCOMPARE(report.folders, 2);
    QCOMPARE(report.bytes, 3 * song_size);
    QCOMPARE(report.trash.size(), std::size_t{2});
    QCOMPARE(report.trash[0], (TrashFolder{u".Trash-1000"_s, 2, 2 * song_size}));
    QCOMPARE(report.trash[1], (TrashFolder{u".Trash"_s, 0, 0}));
    // The trash lies first and its files are out of order, which is not told: b.mp3 before a.mp3 is.
    QCOMPARE(report.ordered_folders, 1);
    QCOMPARE(report.unordered.size(), std::size_t{1});
    QCOMPARE(report.unordered[0], (UnorderedFolder{u"/"_s, 3, 1}));
}

void DriveReportTest::the_order_of_each_folder() {
    const ContentsReport report = report_on(drive({u"a.mp3"_s, u"B.mp3"_s, u"c/"_s, u"c/2.mp3"_s, u"c/1.mp3"_s,
                                                   u"c/sub/"_s, u"c/sub/y.mp3"_s, u"c/sub/x.mp3"_s, u"d/"_s, u"d/only.mp3"_s,
                                                   u"e/"_s}));
    // The top folder is in order; d has one entry and e none, so they do not count.
    QCOMPARE(report.ordered_folders, 3);
    QCOMPARE(report.folders_in_order, 1);
    // A nested folder's path goes all the way down from the top.
    QCOMPARE(report.unordered.size(), std::size_t{2});
    QCOMPARE(report.unordered[0], (UnorderedFolder{u"/c"_s, 3, 1}));
    QCOMPARE(report.unordered[1], (UnorderedFolder{u"/c/sub"_s, 2, 1}));
}

void DriveReportTest::the_fewest_entries_to_move() {
    const ContentsReport report = report_on(
        drive({u"x/"_s, u"x/5.mp3"_s, u"x/1.mp3"_s, u"x/2.mp3"_s, u"x/3.mp3"_s, u"x/4.mp3"_s, u"y/"_s, u"y/4.mp3"_s,
               u"y/3.mp3"_s, u"y/2.mp3"_s, u"y/1.mp3"_s}));
    // x: the last one only has to go to the end; y: backwards, only one stays. The folder that has more to move is first.
    QCOMPARE(report.unordered.size(), std::size_t{2});
    QCOMPARE(report.unordered[0], (UnorderedFolder{u"/y"_s, 4, 3}));
    QCOMPARE(report.unordered[1], (UnorderedFolder{u"/x"_s, 5, 1}));
}

void DriveReportTest::numbers_come_in_their_order() {
    // 2 before 10, as the sort puts them.
    const ContentsReport report = report_on(drive({u"2.mp3"_s, u"10.mp3"_s}));
    QCOMPARE(report.folders_in_order, 1);
    QVERIFY(report.unordered.empty());
}

void DriveReportTest::a_folder_nobody_may_list() {
    if (geteuid() == 0) {
        QSKIP("a superuser lists every folder");
    }
    const QTemporaryDir root;
    QVERIFY(root.isValid());
    const std::filesystem::path top = root.path().toStdString();
    std::ofstream(top / "song.mp3") << "1234";
    std::filesystem::create_directory(top / "lost+found");
    std::filesystem::permissions(top / "lost+found", std::filesystem::perms::none);
    // The folder is made removable again whatever a check below does.
    const auto restore = qScopeGuard([&top] {
        std::filesystem::permissions(top / "lost+found", std::filesystem::perms::owner_all);
    });
    // The core's own readings refuse it; one that only tells what is there skips it and says so.
    QVERIFY_THROWS_EXCEPTION(std::exception, std::ignore = read_contents(top));
    const DriveContents contents = read_contents(top, {}, true);
    const ContentsReport report = report_on(contents);
    QCOMPARE(report.files, 1);
    QCOMPARE(report.folders, 1);
    QCOMPARE(report.unreadable_folders, 1);
}

void DriveReportTest::the_top_folder_nobody_may_list() {
    if (geteuid() == 0) {
        QSKIP("a superuser lists every folder");
    }
    const QTemporaryDir root;
    QVERIFY(root.isValid());
    const std::filesystem::path top = root.path().toStdString();
    std::filesystem::permissions(top, std::filesystem::perms::none);
    const auto restore = qScopeGuard([&top] { std::filesystem::permissions(top, std::filesystem::perms::owner_all); });
    // Not a drive with nothing on it: the reading fails, skipping or not.
    QVERIFY_THROWS_EXCEPTION(std::exception, std::ignore = read_contents(top, {}, true));
}


} // namespace

QTEST_APPLESS_MAIN(DriveReportTest)

#include "drive_report_test.moc"
