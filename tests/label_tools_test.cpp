// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The rules of a drive's name (drives/preparation.h) against the programs that write it, on image files: what
// fitted_label() gives is taken by fatlabel and tune.exfat (the programs libblockdev runs for UDisks' SetLabel) and
// reads back as it was, and what it removes is what they refuse. Nothing here talks to UDisks or a real drive.
#include "preparation.h"

#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

#include <algorithm>
#include <array>

using namespace tidystick;
using namespace Qt::StringLiterals;

namespace {

constexpr qint64 image_bytes = 16LL * 1024 * 1024;
constexpr int tool_limit_ms = 20'000;

struct Result {
    bool ok = false;
    QString output;
};

// Where the system programs are, on a PATH without the administrators' folders as well.
QString where(const QString& tool) {
    return QStandardPaths::findExecutable(tool, {u"/usr/sbin"_s, u"/sbin"_s, u"/usr/bin"_s, u"/bin"_s});
}

Result run(const QString& tool, const QStringList& arguments) {
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    // The programs convert names by the locale, as libblockdev's own call sets it.
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(u"LC_ALL"_s, u"C.UTF-8"_s);
    process.setProcessEnvironment(environment);
    process.start(where(tool), arguments);
    const bool finished = process.waitForFinished(tool_limit_ms);
    return {finished && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0,
            QString::fromUtf8(process.readAll())};
}

bool has_tools() {
    return std::ranges::all_of(std::array{"mkfs.fat", "fatlabel", "mkfs.exfat", "tune.exfat"},
                               [](const char* tool) { return !where(QString::fromLatin1(tool)).isEmpty(); });
}

// exfatprogs prints its version first and the label after "label: ".
QString exfat_label(const QString& output) {
    return output.section(u"label: "_s, 1).trimmed();
}

class LabelToolsTest : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        if (!has_tools()) {
            QSKIP("dosfstools or exfatprogs missing");
        }
    }

    void names_are_taken_by_the_programs_data() {
        QTest::addColumn<FileSystemKind>("kind");
        QTest::addColumn<QString>("text");
        QTest::addColumn<QString>("name");
        QTest::newRow("FAT") << FileSystemKind::fat << u"My music"_s << u"MY MUSIC"_s;
        QTest::newRow("FAT signs") << FileSystemKind::fat << u"a-b_(1)"_s << u"A-B_(1)"_s;
        QTest::newRow("FAT forbidden") << FileSystemKind::fat << u"A/B:+C"_s << u"ABC"_s;
        QTest::newRow("FAT long") << FileSystemKind::fat << u"0123456789 ABC"_s << u"0123456789"_s;
        QTest::newRow("exFAT") << FileSystemKind::exfat << u"My music"_s << u"My music"_s;
        QTest::newRow("exFAT accents") << FileSystemKind::exfat << u"Ťažké ľ"_s << u"Ťažké ľ"_s;
        QTest::newRow("exFAT forbidden") << FileSystemKind::exfat << u"A/B*C"_s << u"ABC"_s;
        QTest::newRow("exFAT long") << FileSystemKind::exfat << u"0123456789 ABC"_s << u"0123456789"_s;
        // 11 UTF-16 characters hold five of these and half of a sixth: the sixth goes whole.
        QTest::newRow("exFAT pairs") << FileSystemKind::exfat << u"😀😀😀😀😀😀"_s << u"😀😀😀😀😀"_s;
    }

    void names_are_taken_by_the_programs() {
        QFETCH(const FileSystemKind, kind);
        QFETCH(const QString, text);
        QFETCH(const QString, name);
        QCOMPARE(fitted_label(text, kind), name);
        QCOMPARE(fitted_label(name, kind), name);
        const QTemporaryDir folder;
        QVERIFY(folder.isValid());
        const QString image = folder.filePath(u"drive.img"_s);
        QFile file(image);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.resize(image_bytes));
        file.close();
        const bool fat = kind == FileSystemKind::fat;
        QVERIFY(run(fat ? u"mkfs.fat"_s : u"mkfs.exfat"_s, {image}).ok);
        const Result set = fat ? run(u"fatlabel"_s, {image, name}) : run(u"tune.exfat"_s, {u"-L"_s, name, image});
        QVERIFY2(set.ok, qPrintable(set.output));
        const Result read = fat ? run(u"fatlabel"_s, {image}) : run(u"tune.exfat"_s, {u"-l"_s, image});
        QVERIFY(read.ok);
        if (fat) {
            // fatlabel prints the label alone.
            QCOMPARE(read.output.trimmed(), name);
        } else {
            QCOMPARE(exfat_label(read.output), name);
        }
    }

    // What fitted_label() takes out is what the programs would refuse.
    void what_is_removed_is_refused_data() {
        QTest::addColumn<FileSystemKind>("kind");
        QTest::addColumn<QString>("text");
        QTest::newRow("FAT slash") << FileSystemKind::fat << u"A/B"_s;
        QTest::newRow("FAT plus") << FileSystemKind::fat << u"A+B"_s;
        QTest::newRow("FAT long") << FileSystemKind::fat << u"ABCDEFGHIJKL"_s;
        QTest::newRow("exFAT slash") << FileSystemKind::exfat << u"A/B"_s;
        QTest::newRow("exFAT star") << FileSystemKind::exfat << u"A*B"_s;
        QTest::newRow("exFAT control") << FileSystemKind::exfat << u"A\x01"_s + u"B"_s;
        QTest::newRow("exFAT long") << FileSystemKind::exfat << u"ABCDEFGHIJKL"_s;
        QTest::newRow("exFAT six pairs") << FileSystemKind::exfat << u"😀😀😀😀😀😀"_s;
    }

    void what_is_removed_is_refused() {
        QFETCH(const FileSystemKind, kind);
        QFETCH(const QString, text);
        QVERIFY(fitted_label(text, kind) != text);
        const QTemporaryDir folder;
        QVERIFY(folder.isValid());
        const QString image = folder.filePath(u"drive.img"_s);
        QFile file(image);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QVERIFY(file.resize(image_bytes));
        file.close();
        const bool fat = kind == FileSystemKind::fat;
        QVERIFY(run(fat ? u"mkfs.fat"_s : u"mkfs.exfat"_s, {image}).ok);
        const Result set = fat ? run(u"fatlabel"_s, {image, text}) : run(u"tune.exfat"_s, {u"-L"_s, text, image});
        // tune.exfat refuses with a nonzero exit; fatlabel 4.2 does the same, older versions print the refusal and exit 0.
        QVERIFY2(!set.ok || fat, qPrintable(set.output));
        // Either way the label is not set.
        const Result read_back = fat ? run(u"fatlabel"_s, {image}) : run(u"tune.exfat"_s, {u"-l"_s, image});
        QVERIFY2(read_back.ok, qPrintable(read_back.output));
        // What reads back: fatlabel prints the label alone.
        const QString read_label = fat ? read_back.output.trimmed() : exfat_label(read_back.output);
        if (text.size() > longest_label) {
            // A name over the limit leaves no label at all, not a shortened one.
            QCOMPARE(read_label, QString());
        } else {
            QVERIFY2(!read_label.contains(text), qPrintable(read_back.output));
        }
    }

    void half_of_a_pair_is_no_character() {
        // What a length limit leaves when it cuts a pair.
        const QString cut = u"ab"_s + QChar(0xd83d);
        QCOMPARE(fitted_label(cut, FileSystemKind::exfat), u"ab"_s);
        QCOMPARE(fitted_label(u"ab"_s + QChar(0xde00), FileSystemKind::exfat), u"ab"_s);
    }

    void exfat_names_may_be_empty() {
        QCOMPARE(fitted_label(QString(), FileSystemKind::exfat), QString());
        QCOMPARE(fitted_label(u" \t "_s, FileSystemKind::exfat), QString());
        QCOMPARE(fitted_label(u"日本"_s, FileSystemKind::fat), QString());
        QCOMPARE(fitted_label(u"日本"_s, FileSystemKind::exfat), u"日本"_s);
    }

    void file_systems_that_can_be_renamed() {
        QCOMPARE(nameable_file_system(u"vfat"_s), FileSystemKind::fat);
        QCOMPARE(nameable_file_system(u"exfat"_s), FileSystemKind::exfat);
        for (const auto& other : {u"ntfs"_s, u"ext4"_s, u"iso9660"_s, QString()}) {
            QVERIFY(!nameable_file_system(other));
        }
    }
};

} // namespace

// A missing tool skips the tests: a run that passes says so by exit status 77, which ctest takes as a skip, not as
// a pass.
int main(int argc, char** argv) {
    const QCoreApplication application(argc, argv);
    LabelToolsTest test;
    const int failed = QTest::qExec(&test, argc, argv);
    constexpr int skipped = 77;
    return failed == 0 && !has_tools() ? skipped : failed;
}

#include "label_tools_test.moc"
