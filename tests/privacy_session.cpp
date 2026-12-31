// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// One session of the window on a mounted FAT image: a read, a conversion setting, a write that converts a song of the
// stick and one added from the computer, an audio preview, an eject, the About box and the manual, then closed. privacy_check.py runs it in a network namespace with no interface, under strace and
// in a home of its own, and judges what it did there (the manual's Privacy section names that script). This
// program checks what only the window can: what the settings file holds, what is left on the stick, what the
// website link and the manual hand to the browser.
//
// A second stick, a folder beside the one with the file to add, is plugged in and never chosen: the trace must not show it
// touched. Arguments: the mounted stick's top folder (empty), a folder with the file to add, and a path of the sandbox where the
// session makes its one probe connect (nothing listens there): the trace must show it, so that a log with no connect
// cannot pass as a traced one.
#include "about_dialog.h"
#include "audio_preview.h"
#include "conversion_settings.h"
#include "main_window.h"
#include "user_manual.h"

#include "fake_drives.h"
#include "on_image.h"
#include "set_order.h"
#include "sound_monitor.h"
#include "translations.h"

#include <QAbstractButton>
#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLabel>
#include <QMessageBox>
#include <QMimeData>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalBlocker>
#include <QSlider>
#include <QTimer>
#include <QTest>
#include <QUrl>

#include <algorithm>
#include <filesystem>
#include <memory>
#include <span>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using namespace Qt::StringLiterals;
using namespace tidystick;
namespace fs = std::filesystem;

namespace {

constexpr int wait_milliseconds = 20'000;
constexpr int two_drives = 2;
constexpr int preview_milliseconds = 500;
constexpr int volume_slider_value = 40;
constexpr int answer_retry_milliseconds = 10;
// The names the program gives itself (app/main.cpp): the settings file is named after them.
const QString organization = u"tidystick"_s;
const QString application_name = u"tidystick"_s;
// What the program may keep: the window's size and place, the columns' order, widths and count (the layout of the
// list), the preview volume, the conversion settings (the manual's Privacy section).
const QStringList known_settings{u"window/geometry"_s,      u"window/list_header"_s, u"window/list_header_weights"_s,
                                 u"window/list_header_columns"_s, u"audio/volume"_s,  u"conversion/mp3"_s,
                                 u"conversion/aac"_s,       u"conversion/vorbis"_s,  u"conversion/flac"_s,
                                 u"conversion/wav"_s,       u"conversion/alac"_s};
constexpr int mp3_kilobits = 192;
// The song privacy_check.py puts into the source folder, on the computer, and what it is converted to.
const QString computer_song = u"computer.flac"_s;
const QString computer_song_converted = u"computer.mp3"_s;
const QString delete_and_write = u"Delete and write"_s;
// The second stick, made by privacy_check.py beside the source folder.
const QString other_stick = u"other-stick"_s;

class PrivacySession : public QObject {
    Q_OBJECT

public:
    PrivacySession(QString stick, QString source, QString probe)
        : m_stick(std::move(stick)), m_source(std::move(source)), m_probe(std::move(probe)) {}

private slots:
    void a_session() {
        // The session plays a preview: on the test's own sound server only, never on the computer's devices.
        QVERIFY2(tidystick::tests::on_the_test_server(), tidystick::tests::refusal);
        const fs::path stick = m_stick.toStdString();
        QVERIFY(fs::is_directory(stick));
        probe_connect();
        fs::copy_file(fs::path(TIDYSTICK_TESTS) / "audio" / "song.flac", stick / "song.flac");
        on_image::make_file(stick / "notes.txt", 1);
        manual::set_opener([this](const QUrl& url) {
            m_opened.append(url);
            return true;
        });
        FakeDrives drives;
        // A conversion setting kept, which the window reads as it opens.
        ConversionSettings conversion = read_conversion_settings();
        conversion.of(AudioFormat::mp3).kilobits = mp3_kilobits;
        save_conversion_settings(conversion);
        MainWindow window(drives);
        window.show();
        drives.plug_in(m_stick, u"MUSIC"_s);
        QTRY_VERIFY_WITH_TIMEOUT(button(window, u"Add files…"_s)->isEnabled(), wait_milliseconds);
        QTRY_COMPARE_WITH_TIMEOUT(on_image::listed(stick), u"song.flac notes.txt"_s, wait_milliseconds);

        // Another stick, open on the computer already: shown in the selector, not read.
        const QString other = QFileInfo(m_source).path() + u'/' + other_stick;
        {
            const QSignalBlocker until_it_is_open(drives);
            drives.plug_in(other, u"OTHER"_s);
            drives.drives.last().mount_point = other;
        }
        drives.announce();
        const auto selectors = window.findChildren<QComboBox*>();
        const bool shows_the_other = std::ranges::any_of(
            selectors, [&other](const QComboBox* one) { return one->count() == two_drives && one->findData(other) >= 0; });
        QVERIFY(shows_the_other);

        // The stick's song marked to be converted to MP3, with the setting kept above.
        window.findChild<DriveView*>()->choose({entry_of(window, u"song.flac"_s)});
        const auto actions = window.findChildren<QAction*>();
        const auto to_mp3 = std::ranges::find(actions, u"To &MP3"_s, &QAction::text);
        QVERIFY(to_mp3 != actions.end());
        QVERIFY((*to_mp3)->isEnabled());
        (*to_mp3)->trigger();
        QVERIFY(has_entry(window, u"song.mp3"_s));

        // A write: one file added from outside the stick, a sort, the write; the question about the replaced song
        // answered.
        QList<QUrl> added;
        for (const fs::directory_entry& file : fs::directory_iterator(fs::path(m_source.toStdString()))) {
            added.append(QUrl::fromLocalFile(QString::fromStdString(file.path().string())));
        }
        QVERIFY(!added.isEmpty());
        QMimeData dropped;
        dropped.setUrls(added);
        QVERIFY(window.model().dropMimeData(&dropped, Qt::CopyAction, 0, 0, {}));
        window.model().sort_entries(top_entry, SortKey::name);
        QTRY_VERIFY_WITH_TIMEOUT(has_entry(window, u"added.txt"_s), wait_milliseconds);
        // The song of the computer is converted too: its own file stays as it is.
        QTRY_VERIFY_WITH_TIMEOUT(has_entry(window, computer_song), wait_milliseconds);
        const fs::path on_computer = fs::path(m_source.toStdString()) / computer_song.toStdString();
        const QByteArray computer_song_bytes = bytes_of(on_computer);
        QVERIFY(!computer_song_bytes.isEmpty());
        const fs::file_time_type computer_song_time = fs::last_write_time(on_computer);
        window.findChild<DriveView*>()->choose({entry_of(window, computer_song)});
        QVERIFY((*to_mp3)->isEnabled());
        (*to_mp3)->trigger();
        QVERIFY(has_entry(window, computer_song_converted));
        QTimer::singleShot(0, this, [] { answer(delete_and_write); });
        QTest::mouseClick(button(window, u"Write"_s), Qt::LeftButton);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(window, u"is written, in the order of your list"_s), wait_milliseconds);
        // Nothing of the write's own is left on the stick: no copy, no work folder.
        QVERIFY(!fs::exists(stick / unfinished_copy));
        for (const char* folder : {first_work_folder, second_work_folder, copy_folder}) {
            QVERIFY(!fs::exists(stick / folder));
        }
        for (const char* folder : rescue_folders) {
            QVERIFY(!fs::exists(stick / folder));
        }
        for (const QUrl& url : added) {
            const QString name = url.fileName() == computer_song ? computer_song_converted : url.fileName();
            QVERIFY(fs::exists(stick / name.toStdString()));
        }
        const bool computer_song_unchanged =
            bytes_of(on_computer) == computer_song_bytes && fs::last_write_time(on_computer) == computer_song_time;
        QVERIFY(computer_song_unchanged);
        QVERIFY(fs::exists(stick / "song.mp3"));
        QVERIFY(!fs::exists(stick / "song.flac"));
        QVERIFY(!fs::exists(conversion_cache()));

        // A preview: the file chosen, played a moment, the volume moved.
        auto* view = window.findChild<DriveView*>();
        QVERIFY(has_entry(window, u"song.mp3"_s));
        view->choose({entry_of(window, u"song.mp3"_s)});
        auto* preview = window.findChild<AudioPreviewBar*>(u"audioPreview"_s);
        QTRY_VERIFY_WITH_TIMEOUT(preview->isEnabled(), wait_milliseconds);
        QCOMPARE(preview->source(), QUrl::fromLocalFile(m_stick + u"/song.mp3"_s));
        preview->findChild<QAbstractButton*>(u"previewPlay"_s)->click();
        // It plays: else the trace would show nothing of what playing touches.
        const auto* position = preview->findChild<QSlider*>(u"previewPosition"_s);
        QTRY_VERIFY_WITH_TIMEOUT(position->value() > 0, wait_milliseconds);
        QTest::qWait(preview_milliseconds);
        preview->findChild<QSlider*>(u"previewVolume"_s)->setValue(volume_slider_value);
        preview->findChild<QAbstractButton*>(u"previewPlay"_s)->click();

        // An eject, so that what it keeps or writes is in the trace and the settings below.
        const auto eject = std::ranges::find(actions, u"&Eject"_s, &QAction::text);
        QVERIFY(eject != actions.end());
        QVERIFY((*eject)->isEnabled());
        (*eject)->trigger();
        QTRY_COMPARE_WITH_TIMEOUT(drives.ejects, QStringList{m_stick}, wait_milliseconds);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(window, u"Safe to unplug"_s), wait_milliseconds);

        // The About box and the manual: nothing is opened by showing them; the website link opens its address
        // when clicked, the manual its page on the website, both handed to the browser and fetched by the program never.
        AboutDialog about;
        about.show();
        QVERIFY(m_opened.isEmpty());
        emit about.findChild<QLabel*>(u"websiteLabel"_s)->linkActivated(QString::fromLatin1(manual::website_url));
        QCOMPARE(m_opened, QList<QUrl>{QUrl(QString::fromLatin1(manual::website_url))});
        m_opened.clear();
        about.close();
        // The manual: the browser is handed the website's manual page in the window's language, nothing else.
        manual::open_contents(&window);
        QCOMPARE(m_opened, QList<QUrl>{manual::url_for(installed_ui_language())});
        QVERIFY(m_opened.first().toString().startsWith(QString::fromLatin1(manual::website_url) + u'/'));

        QVERIFY(window.close());
        // The settings file holds the keys named above and no other.
        QSettings settings;
        settings.sync();
        const QStringList keys = settings.allKeys();
        QVERIFY2(!keys.isEmpty(), "the session saved nothing: the check would pass on any file");
        for (const QString& key : keys) {
            QVERIFY2(known_settings.contains(key), qPrintable(u"a setting nothing names: %1"_s.arg(key)));
        }
        QVERIFY2(QFileInfo::exists(settings.fileName()), qPrintable(settings.fileName()));
    }

private:
    // A connect to a local socket nobody listens on: it fails, and the trace shows the call.
    void probe_connect() const {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const QByteArray path = QFile::encodeName(m_probe);
        QVERIFY(path.size() < static_cast<qsizetype>(sizeof(address.sun_path)));
        std::ranges::copy(path, static_cast<char*>(address.sun_path));
        const int probe = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (probe < 0) {
            QFAIL("no socket for the probe");
        }
        const auto close_probe = qScopeGuard([probe] { ::close(probe); });
        // The sockets API takes its address as the general type.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
        QCOMPARE(::connect(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address)), -1);
    }

    [[nodiscard]] static QByteArray bytes_of(const fs::path& path) {
        QFile file(QString::fromStdString(path.string()));
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }

    // Presses the button of that text in the question that opens, waiting for it a while.
    static void answer(const QString& text, int tries_left = wait_milliseconds / answer_retry_milliseconds) {
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (box == nullptr) {
            if (tries_left > 0) {
                QTimer::singleShot(answer_retry_milliseconds, [text, tries_left] { answer(text, tries_left - 1); });
            }
            return;
        }
        for (QAbstractButton* one : box->buttons()) {
            if (one->text().remove(u'&') == text) {
                one->click();
                return;
            }
        }
        box->reject();
    }

    [[nodiscard]] static QAbstractButton* button(const MainWindow& window, const QString& text) {
        const auto buttons = window.findChildren<QAbstractButton*>();
        const auto found = std::ranges::find_if(
            buttons, [&text](const QAbstractButton* one) { return one->text().remove(u'&') == text; });
        return found == buttons.end() ? nullptr : *found;
    }

    // The entry of that name in the list, or no_entry.
    [[nodiscard]] static int entry_of(MainWindow& window, const QString& name) {
        const Arrangement& list = window.model().arrangement();
        for (const int number : list.shown_entries()) {
            if (number != top_entry && list.name(number) == name) {
                return number;
            }
        }
        return no_entry;
    }

    [[nodiscard]] static bool has_entry(MainWindow& window, const QString& name) {
        return entry_of(window, name) != no_entry;
    }

    [[nodiscard]] static bool shows_part(const MainWindow& window, const QString& text) {
        const auto labels = window.findChildren<QLabel*>();
        return std::ranges::any_of(labels, [&text](const QLabel* label) {
            return label->isVisible() && label->text().contains(text);
        });
    }

    QString m_stick;
    QString m_source;
    QString m_probe;
    QList<QUrl> m_opened;
};

} // namespace

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    const QApplication application(argc, argv);
    QCoreApplication::setOrganizationName(organization);
    QCoreApplication::setApplicationName(application_name);
    install_translations(*QCoreApplication::instance(), QLocale(QLocale::English));
    const std::span arguments(argv, static_cast<std::size_t>(argc));
    constexpr std::size_t expected_arguments = 4;
    if (arguments.size() != expected_arguments || !fs::is_directory(arguments[1]) || !fs::is_directory(arguments[2])) {
        qCritical("usage: privacy_session STICK_FOLDER SOURCE_FOLDER PROBE_SOCKET_PATH");
        return 2;
    }
    PrivacySession test(QString::fromLocal8Bit(arguments[1]), QString::fromLocal8Bit(arguments[2]),
                        QString::fromLocal8Bit(arguments[3]));
    return QTest::qExec(&test, 1, argv);
}

#include "privacy_session.moc"
