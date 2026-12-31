// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The drives library on the machine's own UDisks and images of drives. No call reaches a device whose backing file
// is not an image of this run, none may ask for a password, and none formats: loop devices are the administrator's.
// The library lists the computer's own drives too, but their free space, which would keep them in use, is not asked
// (__wrap_statvfs at the end of this file).
// Exit status 77: UDisks sets up no image here.
#include "drive.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QRegularExpression>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

#include <algorithm>
#include <cerrno>
#include <functional>
#include <utility>

#include <sys/statvfs.h>

using namespace Qt::StringLiterals;
using namespace tidystick;

namespace {

constexpr int skipped = 77;
constexpr qint64 kib = 1024;
constexpr qint64 image_bytes = 64 * kib * kib;
// Where the partitions start, and what is left free behind their file system for a GPT's copy.
constexpr qint64 margin = kib * kib;
constexpr qint64 sector_bytes = 512;
constexpr int command_limit_ms = 30'000;
constexpr int probe_limit_ms = 10'000;
// The name images.py looks for when it clears what a killed run left behind: the process's id follows.
constexpr auto scratch_name = "tidystick-test-%1-XXXXXX"_L1;
constexpr qsizetype random_letters = 6;
// Where mountinfo has the mount point, and behind its " - " the device.
constexpr qsizetype mount_point_field = 4;
constexpr qsizetype source_field = 3;

struct Output {
    bool good = false;
    QString text;
};

Output run(const QString& program, const QStringList& words, const QByteArray& input = {}) {
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    const QString found = QStandardPaths::findExecutable(program);
    process.start(found.isEmpty() ? QStandardPaths::findExecutable(program, {u"/usr/sbin"_s}) : found, words);
    process.write(input);
    process.closeWriteChannel();
    const bool ended = process.waitForFinished(command_limit_ms);
    return {.good = ended && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0,
            .text = QString::fromUtf8(process.readAll())};
}

Output udisks_command(const QStringList& words) {
    return run(u"udisksctl"_s, words + QStringList{u"--no-user-interaction"_s});
}

// The file behind a loop device, empty for any other device.
QString backing_file(const QString& device) {
    QFile backing(u"/sys/block/%1/loop/backing_file"_s.arg(device.section(u'/', -1)));
    return backing.open(QIODevice::ReadOnly) ? QFile::decodeName(backing.readAll().trimmed()) : QString();
}

// An image as a loop device, taken away again at the end.
class Attached {
public:
    Attached(QString image_file, const QStringList& options) : image(std::move(image_file)) {
        const Output output = udisks_command(QStringList{u"loop-setup"_s, u"-f"_s, image} + options);
        const auto match = QRegularExpression(u"/dev/loop\\d+"_s).match(output.text);
        message = output.text;
        if (match.hasMatch()) {
            name = match.captured();
        }
    }

    ~Attached() {
        if (!ours()) {
            return;
        }
        // images.py's detach(): the unmount retried while the desktop holds the mount, then the loop device
        // taken away, and a mount that stays reported, as the image would not hold the writes.
        const QString code = u"import sys; sys.path.insert(0, '%1'); import images; images.detach('%2')"_s.arg(
            QStringLiteral(TIDYSTICK_TESTS), name);
        const Output taken = run(u"python3"_s, {u"-c"_s, code});
        if (!taken.good) {
            const QString notice = u"the loop device may be left behind: "_s + taken.text;
            // The trial image of possible() is taken away before any test runs, where a failure would count for none.
            if (QTest::currentTestFunction() == nullptr) {
                qWarning().noquote() << notice;
            } else {
                QTest::qFail(qPrintable(notice), __FILE__, __LINE__);
            }
        }
    }

    Q_DISABLE_COPY_MOVE(Attached)

    // The device is there and has our image behind it.
    bool ours() const {
        return !name.isEmpty() && backing_file(name) == image;
    }

    const QString& device() const {
        return name;
    }

    QString id() const {
        return name + u'@' + image;
    }

    const QString& answer() const {
        return message;
    }

private:
    QString image;
    QString name;
    QString message;
};

// Whether a mount has that place and device.
bool any_mount(const std::function<bool(const QByteArray& place, const QByteArray& source)>& is) {
    QFile table(u"/proc/self/mountinfo"_s);
    return table.open(QIODevice::ReadOnly) &&
           std::ranges::any_of(table.readAll().split('\n'), [&](const QByteArray& line) {
               return is(line.split(' ').value(mount_point_field),
                         line.mid(line.indexOf(" - ")).split(' ').value(source_field));
           });
}

bool mounted(const QString& device) {
    return any_mount([&](const QByteArray&, const QByteArray& source) {
        return source == device.toUtf8() || source.startsWith(device.toUtf8() + 'p');
    });
}

// Whether an image of this run is mounted there.
bool is_place_of_an_image(const QByteArray& place) {
    static const QRegularExpression partition(u"(?<=\\d)p\\d+$"_s);
    const QString scratch_start = QString(scratch_name).arg(QCoreApplication::applicationPid()).chopped(random_letters);
    return any_mount([&](const QByteArray& each, const QByteArray& source) {
        return each == place && backing_file(QString::fromUtf8(source).remove(partition)).contains(scratch_start);
    });
}

class DrivesOnImagesTest : public QObject {
    Q_OBJECT

public:
    bool possible() {
        // images.detach() runs under it.
        if (QStandardPaths::findExecutable(u"python3"_s).isEmpty()) {
            qInfo() << "skipped, no python3 to take the loop devices away";
            return false;
        }
        const QString image = new_image(u"trial"_s);
        const Attached trial(image, {});
        if (!trial.ours()) {
            qInfo().noquote() << "skipped, UDisks sets up no loop device here:" << trial.answer();
            return false;
        }
        return true;
    }

    [[nodiscard]] bool skipped_rows() const {
        return rows_skipped;
    }

private slots:
    void drives_data();
    void drives();
    void as_prepared_data();
    void as_prepared();

private:
    QTemporaryDir scratch{QDir(QDir::tempPath()).filePath(QString(scratch_name).arg(QCoreApplication::applicationPid()))};

    QString new_image(const QString& name, qint64 size = image_bytes) const {
        const QString image = scratch.filePath(name + u".img"_s);
        QFile file(image);
        if (!file.open(QIODevice::WriteOnly) || !file.resize(size)) {
            qWarning() << "no image";
        }
        return image;
    }

    bool rows_skipped = false;
};

void DrivesOnImagesTest::drives_data() {
    QTest::addColumn<QString>("table");
    QTest::addColumn<QStringList>("format");
    QTest::addColumn<bool>("read_only");
    QTest::addColumn<QString>("file_system");
    QTest::addColumn<DriveState>("state");
    QTest::addColumn<DriveReason>("reason");
    const auto row = [](const char* name, const char* table, const char* format, const char* file_system,
                        DriveState state, DriveReason reason, bool read_only = false) {
        QTest::newRow(name) << QString::fromLatin1(table)
                            << QString::fromLatin1(format).split(u' ', Qt::SkipEmptyParts) << read_only
                            << QString::fromLatin1(file_system) << state << reason;
    };
    constexpr auto usable = DriveState::usable;
    constexpr auto locked = DriveState::locked;
    constexpr auto fat = "mkfs.fat -F 32 -n TIDYTEST";
    constexpr auto fat_in_partition = "mkfs.fat -F 32 -n TIDYTEST --offset=START";
    row("FAT", "", fat, "vfat", usable, DriveReason::none);
    row("exFAT", "", "mkfs.exfat -L TIDYTEST", "exfat", usable, DriveReason::none);
    row("FAT partition", "label: dos\nSTART,,c\n", fat_in_partition, "vfat", usable, DriveReason::none);
    row("active FAT partition", "label: dos\nSTART,,c,*\n", fat_in_partition, "vfat", DriveState::warned,
        DriveReason::active_partition);
    row("EFI partition in MBR", "label: dos\nSTART,,ef\n", fat_in_partition, "vfat", locked, DriveReason::boot_partition);
    row("EFI partition in GPT", "label: gpt\nSTART,,U\n", fat_in_partition, "vfat", locked, DriveReason::boot_partition);
    row("empty partition", "label: dos\nSTART,,c\n", "", "", locked, DriveReason::no_file_system);
    row("empty", "", "", "", locked, DriveReason::no_file_system);
    row("ext4", "", "mkfs.ext4 -q -F", "ext4", locked, DriveReason::other_file_system);
    row("ISO image", "", "iso", "iso9660", locked, DriveReason::boot_image);
    row("write-protected FAT", "", fat, "vfat", locked, DriveReason::write_protected, true);
}

void DrivesOnImagesTest::drives() {
    QFETCH(QString, table);
    QFETCH(QStringList, format);
    QFETCH(const bool, read_only);
    QFETCH(const QString, file_system);
    QFETCH(const DriveState, state);
    QFETCH(const DriveReason, reason);
    const QString start = QString::number(margin / sector_bytes);
    table.replace(u"START"_s, start);
    format.replaceInStrings(u"START"_s, start);
    const QString image = new_image(QString::fromLatin1(QTest::currentDataTag()).replace(u' ', u'-'));
    if (!table.isEmpty()) {
        const Output output = run(u"sfdisk"_s, {u"-q"_s, image}, table.toUtf8());
        QVERIFY2(output.good, qPrintable(output.text));
    }
    if (format.value(0) == "iso"_L1) {
        const QString files = scratch.filePath(u"files"_s);
        QVERIFY(QDir().mkpath(files));
        const Output output =
            run(u"genisoimage"_s, {u"-quiet"_s, u"-V"_s, u"TIDYTEST"_s, u"-o"_s, image, files});
        if (!output.good) {
            rows_skipped = true;
            QSKIP("no genisoimage");
        }
    } else if (!format.isEmpty()) {
        QStringList words = format.mid(1) << image;
        if (!table.isEmpty()) {
            words << QString::number((image_bytes - (2 * margin)) / kib);
        }
        const Output output = run(format.first(), words);
        QVERIFY2(output.good, qPrintable(output.text));
    }

    const Attached attached(image, read_only ? QStringList{u"-r"_s} : QStringList{});
    QVERIFY2(attached.ours(), qPrintable(attached.answer()));
    DriveSources sources;
    sources.loop_devices = {attached.device()};
    sources.may_ask = false;
    Drives drives(sources);
    const auto found = [&] {
        for (const Drive& drive : drives.list()) {
            if (drive.id == attached.id()) {
                return drive;
            }
        }
        return Drive{};
    };
    QTRY_COMPARE_WITH_TIMEOUT(found().file_system, file_system, probe_limit_ms);
    QTRY_COMPARE_WITH_TIMEOUT(found().id, attached.id(), probe_limit_ms);
    QTRY_COMPARE_WITH_TIMEOUT(found().partitions, table.isEmpty() ? 0 : 1, probe_limit_ms);
    const Drive drive = found();
    QCOMPARE(drive.reason, reason);
    QCOMPARE(drive.state, state);
    QCOMPARE(drive.size, QFileInfo(image).size());
    QCOMPARE(drive.write_protected, read_only);
    QSignalSpy not_prepared(&drives, &Drives::prepare_failed);
    drives.prepare(drive, {});
    QVERIFY(not_prepared.wait());
    QCOMPARE(not_prepared.first().at(1).value<DriveError>(), DriveError::locked);
    if (state == DriveState::locked) {
        return;
    }
    QCOMPARE(drive.label, u"TIDYTEST"_s);

    QVERIFY(attached.ours());
    QSignalSpy opened(&drives, &Drives::mounted);
    const QSignalSpy not_opened(&drives, &Drives::mount_failed);
    drives.mount(drive.id);
    QVERIFY2(opened.wait(), not_opened.isEmpty() ? "no answer" : "refused");
    const QString place = opened.first().at(1).toString();
    QVERIFY(mounted(attached.device()));
    QTRY_COMPARE(found().mount_point, place);
    QTRY_VERIFY(found().free_space.value_or(FreeSpace()).bytes > 0);

    const auto eject = [&] {
        QSignalSpy closed(&drives, &Drives::ejected);
        const QSignalSpy not_closed(&drives, &Drives::eject_failed);
        if (attached.ours()) {
            drives.eject(drive.id);
            static_cast<void>(QTest::qWaitFor([&] { return !closed.isEmpty() || !not_closed.isEmpty(); }));
        }
        return std::pair(!closed.isEmpty(),
                         not_closed.isEmpty() ? DriveError::failed : not_closed.first().at(1).value<DriveError>());
    };
    QFile used(place + u"/in-use"_s);
    QVERIFY(used.open(QIODevice::WriteOnly));
    QCOMPARE(eject(), std::pair(false, DriveError::busy));
    QVERIFY(mounted(attached.device()));
    used.close();
    QVERIFY(eject().first);
    QVERIFY(!mounted(attached.device()));
    QTRY_COMPARE(found().mount_point, QString());
}

// The layout and file system that Drives::prepare() asks UDisks for, made by the programs UDisks runs.
void DrivesOnImagesTest::as_prepared_data() {
    QTest::addColumn<qint64>("size");
    QTest::addColumn<FileSystemKind>("kind");
    QTest::addColumn<QString>("type");
    QTest::addColumn<QString>("file_system");
    QTest::addColumn<QString>("version");
    constexpr qint64 fat32_size = 600 * kib * kib;
    QTest::newRow("FAT32") << fat32_size << FileSystemKind::fat << u"c"_s << u"vfat"_s << u"FAT32"_s;
    QTest::newRow("FAT16") << image_bytes << FileSystemKind::fat << u"e"_s << u"vfat"_s << u"FAT16"_s;
    QTest::newRow("exFAT") << image_bytes << FileSystemKind::exfat << u"7"_s << u"exfat"_s << u"1.0"_s;
}

void DrivesOnImagesTest::as_prepared() {
    QFETCH(const qint64, size);
    QFETCH(const FileSystemKind, kind);
    QFETCH(const QString, type);
    QFETCH(const QString, file_system);
    QFETCH(const QString, version);
    const QString label = prepared_label(u"Moja hudba 2"_s);
    const PreparedPartition partition = prepared_partition(size, kind);
    QCOMPARE(partition.start, margin);
    QCOMPARE(partition.size, 0);
    const QString name = QString::fromLatin1(QTest::currentDataTag());
    // mkfs.exfat takes no offset: the file system is made alone and copied in.
    const QString part_image = new_image(name + u"-part"_s, size - partition.start);
    const Output made = kind == FileSystemKind::exfat ? run(u"mkfs.exfat"_s, {u"-L"_s, label, part_image})
                                                      : run(u"mkfs.vfat"_s, {u"-n"_s, label, part_image});
    QVERIFY2(made.good, qPrintable(made.text));
    const QString image = new_image(name, size);
    const Output divided = run(u"sfdisk"_s, {u"-q"_s, image},
                               u"label: dos\n%1,,%2\n"_s.arg(partition.start / sector_bytes).arg(partition.type.mid(2)).toUtf8());
    QVERIFY2(divided.good, qPrintable(divided.text));
    QCOMPARE(run(u"sfdisk"_s, {u"--part-type"_s, image, u"1"_s}).text.trimmed(), type);
    const Output copied = run(u"dd"_s, {u"if="_s + part_image, u"of="_s + image, u"bs=1M"_s, u"seek=1"_s,
                                        u"conv=notrunc,sparse"_s, u"status=none"_s});
    QVERIFY2(copied.good, qPrintable(copied.text));
    QCOMPARE(run(u"blkid"_s, {u"-p"_s, u"-o"_s, u"value"_s, u"-s"_s, u"VERSION"_s, part_image}).text.trimmed(), version);

    const Attached attached(image, {});
    QVERIFY2(attached.ours(), qPrintable(attached.answer()));
    DriveSources sources;
    sources.loop_devices = {attached.device()};
    sources.may_ask = false;
    Drives drives(sources);
    const auto found = [&] {
        const QList<Drive> list = drives.list();
        const auto drive = std::ranges::find(list, attached.id(), &Drive::id);
        return drive == list.end() ? Drive{} : *drive;
    };
    QTRY_COMPARE_WITH_TIMEOUT(found().file_system, file_system, probe_limit_ms);
    QCOMPARE(found().label, label);
    QCOMPARE(found().partitions, 1);
    QCOMPARE(found().state, DriveState::usable);
    QCOMPARE(found().part_size, size - partition.start);
    QSignalSpy opened(&drives, &Drives::mounted);
    drives.mount(attached.id());
    QVERIFY(opened.wait());
    QSignalSpy closed(&drives, &Drives::ejected);
    drives.eject(attached.id());
    QVERIFY(closed.wait());
}

} // namespace

// The library's question for the free space, linked over by --wrap (CMakeLists.txt): answered for an image of this run
// alone.
// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __real_statvfs(const char* path, struct statvfs* status);

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __wrap_statvfs(const char* path, struct statvfs* status) {
    if (!is_place_of_an_image(path)) {
        errno = EACCES;
        return -1;
    }
    return __real_statvfs(path, status);
}

int main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    DrivesOnImagesTest test;
    if (!test.possible()) {
        return skipped;
    }
    const int failed = QTest::qExec(&test, argc, argv);
    // A run that skipped a row is no pass.
    return failed == 0 && test.skipped_rows() ? skipped : failed;
}

#include "drives_on_images_test.moc"
