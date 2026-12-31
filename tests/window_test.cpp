// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// With a mounted image's top folder as its first argument (write_on_images.py) also what needs a real drive.
#include "about_dialog.h"
#include "action_icons.h"
#include "app_icon.h"
#include "app_icon_sizes.h"
#include "audio_preview.h"
#include "conversion_settings.h"
#include "copy_folders.h"
#include "drive_texts.h"
#include "files_to_copy.h"
#include "incoming.h"
#include "main_window.h"

#include "audio_tags_gate.h"
#include "fake_drives.h"
#include "info_dialog.h"
#include "lstat_answer.h"
#include "on_image.h"
#include "prepare_dialog.h"
#include "preview_read_gate.h"
#include "rename_drive_dialog.h"
#include "sound_monitor.h"
#include "set_order.h"
#include "translations.h"
#include "user_manual.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QClipboard>
#include <QDialogButtonBox>
#include <QDir>
#include <QDirIterator>
#include <QDropEvent>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QHeaderView>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QMimeData>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QScopeGuard>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QSettings>
#include <QSignalSpy>
#include <QSlider>
#include <QStandardItemModel>
#include <QStyle>
#include <QTemporaryDir>
#include <QTemporaryFile>
#include <QTest>
#include <QTextBrowser>
#include <QTextDocument>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QTranslator>
#include <QtMultimedia/qaudio.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace Qt::StringLiterals;
using namespace tidystick;
using tidystick::tests::SoundMonitor;
namespace fs = std::filesystem;

namespace {

// The audio bar's tests listen to the test's own silent output (tests/silent_audio.py). The file they play is a sine
// (tests/audio/tone.flac: 440 Hz, amplitude 0.5, 10 s, made by ffmpeg's sine source with volume=4).
constexpr const char* tone_file = "tone.flac";
constexpr double tone_hertz = 440.0;
// What is heard in the last such stretch counts: sound or silence, the tone's share of the power in it.
constexpr int listen_milliseconds = 300;
// After a pause or a stop, sound already on its way to the output may still arrive for this long.
constexpr int settle_milliseconds = 400;
// A level (root mean square, 0 to 1) above this is sound, one below it silence.
constexpr double audible_level = 0.01;
constexpr double silent_level = 0.0005;
constexpr double least_tone_share = 0.9;
// How far a level may be from the one a volume gives it, as a share of the loud level.
constexpr double level_tolerance = 0.1;
constexpr int wait_milliseconds = 20'000;
constexpr int short_wait_milliseconds = 200;
constexpr int retry_milliseconds = 10;
// How often a modal no queued answer or step waits for is looked for, before the test fails on it.
constexpr int modal_watchdog_milliseconds = 100;
// How often a dialog step looks for its dialog before it fails.
constexpr int retry_limit = wait_milliseconds / retry_milliseconds;
// The bundled icon sizes come from app_icon_sizes.h, generated from the one source in CMakeLists.txt.
// The toolbar's and the menus' sizes, and the margin a drawing keeps free (2 of 24 units, at least a pixel).
constexpr std::array action_icon_sizes{16, 22, 24, 32, 48};
constexpr int action_icon_margin_divisor = 12;

// The WCAG 2.x relative luminance and contrast of two colours.
constexpr double red_weight = 0.2126;
constexpr double green_weight = 0.7152;
constexpr double blue_weight = 0.0722;
constexpr double channel_threshold = 0.04045;
constexpr double channel_divisor = 12.92;
constexpr double gamma = 2.4;
// WCAG's channel step and the ratio's offset are different numbers; each has its own constant.
constexpr double channel_offset = 0.055;
constexpr double contrast_offset = 0.05;

double channel_luminance(double value) {
    return value <= channel_threshold ? value / channel_divisor : std::pow((value + channel_offset) / (1 + channel_offset), gamma);
}

double luminance_of(const QColor& colour) {
    return red_weight * channel_luminance(colour.redF()) + green_weight * channel_luminance(colour.greenF()) +
           blue_weight * channel_luminance(colour.blueF());
}

// The colour in the picture that lies farthest, in lightness, from its top left pixel: the ink of a glyph or drawing on
// its ground.
// Lightness between the dark ink of a light scheme and the light ink of a dark one.
constexpr double middle_lightness = 0.5;

QColor ink_on_corner_ground(const QImage& picture) {
    const QColor ground = picture.pixelColor(0, 0);
    QColor farthest = ground;
    for (int row = 0; row < picture.height(); ++row) {
        for (int column = 0; column < picture.width(); ++column) {
            const QColor pixel = picture.pixelColor(column, row);
            if (std::abs(pixel.lightnessF() - ground.lightnessF()) > std::abs(farthest.lightnessF() - ground.lightnessF())) {
                farthest = pixel;
            }
        }
    }
    return farthest;
}

// A dark scheme's text and grounds (Breeze Dark's values, as in the mark colours' contrast test).
QPalette dark_palette_of(const QPalette& light) {
    constexpr int ground = 0x23;
    constexpr int alternate = 0x2d;
    constexpr int blue_step = 3;
    constexpr int text = 0xfa;
    QPalette dark = light;
    dark.setColor(QPalette::Window, QColor(ground, ground, ground + blue_step));
    dark.setColor(QPalette::Base, QColor(ground, ground, ground + blue_step));
    dark.setColor(QPalette::AlternateBase, QColor(alternate, alternate, alternate + blue_step));
    dark.setColor(QPalette::WindowText, QColor(text, text, text));
    dark.setColor(QPalette::Text, QColor(text, text, text));
    dark.setColor(QPalette::ButtonText, QColor(text, text, text));
    return dark;
}

double contrast_ratio(const QColor& first, const QColor& second) {
    const double lighter = std::max(luminance_of(first), luminance_of(second));
    const double darker = std::min(luminance_of(first), luminance_of(second));
    return (lighter + contrast_offset) / (darker + contrast_offset);
}

// Numbers as the expected texts write them, whatever the default was; back as they were after.
auto english_numbers() {
    const QLocale before;
    QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
    return qScopeGuard([before] { QLocale::setDefault(before); });
}

// Does something at the moment the window shows a text with the given part.
class ActionAtNotice : public QObject {
public:
    ActionAtNotice(QWidget* window, QString part, std::function<void()> action)
        : m_window(window), m_part(std::move(part)), m_action(std::move(action)) {
        qApp->installEventFilter(this);
    }

    bool eventFilter(QObject* object, QEvent* event) override {
        if (event->type() == QEvent::Show &&
            std::ranges::any_of(m_window->findChildren<QLabel*>(),
                                [this](const QLabel* label) { return label->text().contains(m_part); })) {
            m_action();
        }
        return QObject::eventFilter(object, event);
    }

private:
    QWidget* m_window;
    QString m_part;
    std::function<void()> m_action;
};

// Does something once, as the button gets disabled for the given time, the first by default.
class ActionAtDisabling : public QObject {
public:
    ActionAtDisabling(QWidget* button, std::function<void()> action, int time = 1)
        : m_button(button), m_action(std::move(action)), m_left(time) {
        button->installEventFilter(this);
    }

    bool eventFilter(QObject* object, QEvent* event) override {
        if (event->type() == QEvent::EnabledChange && !m_button->isEnabled() && m_action && --m_left == 0) {
            std::exchange(m_action, {})();
        }
        return QObject::eventFilter(object, event);
    }

private:
    QWidget* m_button;
    std::function<void()> m_action;
    int m_left;
};

// Set by a test: the next flush of the drive answers as a drive that failed does. The write runs on a thread of its own.
std::atomic<bool>& fails_a_flush() {
    static std::atomic<bool> fails = false;
    return fails;
}

// A file whose opening for reading hangs until let_go(), as on a failing drive: a FIFO nobody writes to. It is let go
// after a while anyway, so that a window that waits for it on its own thread fails the test instead of hanging it.
class HangingFile {
public:
    explicit HangingFile(fs::path path) : m_path(std::move(path)) {
        fs::remove(m_path);
        constexpr mode_t owner_only = 0600;
        if (mkfifo(m_path.c_str(), owner_only) != 0) {
            qFatal("no FIFO");
        }
        m_guard = std::jthread([this](const std::stop_token& stop) {
            std::mutex mutex;
            std::unique_lock lock(mutex);
            std::condition_variable_any ended;
            constexpr std::chrono::seconds longest_hold{4};
            if (!ended.wait_for(lock, stop, longest_hold, [&stop] { return stop.stop_requested(); })) {
                let_go();
            }
        });
    }
    ~HangingFile() {
        let_go();
        m_guard = {};
        if (m_writer >= 0) {
            close(m_writer);
        }
    }
    HangingFile(const HangingFile&) = delete;
    HangingFile& operator=(const HangingFile&) = delete;
    HangingFile(HangingFile&&) = delete;
    HangingFile& operator=(HangingFile&&) = delete;

    [[nodiscard]] const fs::path& path() const { return m_path; }
    void let_go() {
        // Opened both ways it waits for nobody, and a reader's opening ends.
        if (!m_let_go.exchange(true)) {
            m_writer = open(m_path.c_str(), O_RDWR | O_CLOEXEC); // NOLINT(cppcoreguidelines-pro-type-vararg): POSIX open
        }
    }
    [[nodiscard]] bool is_let_go() const { return m_let_go; }

private:
    fs::path m_path;
    std::atomic<bool> m_let_go = false;
    int m_writer = -1;
    std::jthread m_guard;
};

// hicolor holds none of the names the window asks a theme for; the theme before it comes back at the end.
class ThemeWithoutIcons {
public:
    ThemeWithoutIcons() : m_before(QIcon::themeName()) { QIcon::setThemeName(u"hicolor"_s); }
    ~ThemeWithoutIcons() { QIcon::setThemeName(m_before); }
    Q_DISABLE_COPY_MOVE(ThemeWithoutIcons)

private:
    QString m_before;
};

class WindowTest : public QObject {
    Q_OBJECT

public:
    explicit WindowTest(QString root) : m_root(std::move(root)) {
        connect(&m_modal_watchdog, &QTimer::timeout, this, [this] { reject_unexpected_modal(); });
    }

private slots:
    void init() {
        if (m_root.isEmpty() && QByteArray(QTest::currentTestFunction()).startsWith("image_")) {
            QSKIP("needs a mounted image");
        }
        // The audio bar plays: only on the test's own sound server, never on the user's devices.
        if (QByteArray(QTest::currentTestFunction()).startsWith("image_audio_bar")) {
            QVERIFY2(tests::on_the_test_server(), tests::refusal);
        }
        QVERIFY(m_files.isValid());
        fs::remove_all(m_files.filePath(u"from"_s).toStdString());
        fs::create_directory(m_files.filePath(u"from"_s).toStdString());
        if (!m_root.isEmpty()) {
            on_image::clear(m_root.toStdString());
        }
        // A failed test's answer must not click into the next one.
        m_answers.clear();
        m_before_answer = {};
        m_dialog_steps.clear();
        m_info_steps.clear();
        m_rename_steps.clear();
        m_file_steps.clear();
        ++m_generation;
        m_unexpected_modal = nullptr;
        m_drives = std::make_unique<FakeDrives>();
        m_window = std::make_unique<MainWindow>(*m_drives);
        m_window->show();
        // An unexpected modal would otherwise hang the test to the suite's time limit.
        m_modal_watchdog.start(modal_watchdog_milliseconds);
    }

    void cleanup() {
        m_modal_watchdog.stop();
        // Noted before the window goes: with it gone, no modal can be seen anyway.
        const bool question_open = QApplication::activeModalWidget() != nullptr;
        // A step left over never ran, as its question or dialog did not open: none of its checks were made.
        const bool never_ran = !m_answers.isEmpty() || !m_dialog_steps.isEmpty() || !m_info_steps.isEmpty() ||
                               !m_rename_steps.isEmpty() || !m_file_steps.isEmpty() || m_before_answer;
        // Before any check: a failing one returns, and init() would destroy the drives under the window left.
        m_window.reset();
        m_drives.reset();
        m_sound.reset();
        QVERIFY2(!question_open, "a question is open");
        if (!QTest::currentTestFailed()) {
            QVERIFY2(!never_ran, "a question or dialog the test waits for never opened");
        }
    }

    void starts_empty() {
        QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
        QVERIFY(!button(u"Write"_s)->isEnabled());
        QVERIFY(!button(u"Eject"_s)->isEnabled());
        m_drives->service_state = DriveService::missing;
        m_drives->announce();
        QVERIFY(shows(u"Sticks and cards cannot be found"_s));
        m_drives->service_state = DriveService::ready;
        m_drives->announce();
        QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
    }

    // Every page with a picture shows one whatever the desktop's icon theme holds: hicolor holds none of the names,
    // and Debian's Adwaita lacks "dialog-warning" among others.
    void pages_show_a_picture_when_the_theme_lacks_the_icons() {
        const ThemeWithoutIcons theme;
        QVERIFY(QIcon::fromTheme(u"dialog-warning"_s).isNull());
        QVERIFY(QIcon::fromTheme(u"drive-removable-media"_s).isNull());
        // The empty page was drawn before the theme changed.
        m_drives->announce();
        QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
        QVERIFY(shows_picture());
        m_drives->service_state = DriveService::missing;
        m_drives->announce();
        QVERIFY(shows(u"Sticks and cards cannot be found"_s));
        QVERIFY(shows_picture());
        m_drives->service_state = DriveService::ready;
        m_drives->mount_error = DriveError::no_service;
        m_drives->plug_in(u"/nowhere"_s, u"MUSIC"_s);
        QTRY_VERIFY(shows(u"MUSIC (32 GB) could not be opened"_s));
        QVERIFY(shows_picture());
        m_drives->pull_out(u"/nowhere"_s);
        m_drives->mount_error.reset();
        m_drives->plug_in(u"/locked"_s, u"LOCKED"_s, DriveReason::write_protected, DriveState::locked);
        QVERIFY(shows(u"LOCKED (32 GB) is left as it is"_s));
        QVERIFY(shows_picture());
        m_drives->pull_out(u"/locked"_s);
        // A folder is no FAT drive and lists nothing: the list's pictures are the model's.
        DriveModel model;
        DriveContents contents;
        contents.entries = {{.folder = true, .children = {1, 2, 3}},
                            {.name = "folder", .folder = true, .parent = top_entry},
                            {.name = ".Trash-1000", .folder = true, .parent = top_entry},
                            {.name = "song.mp3", .parent = top_entry}};
        model.set_arrangement(Arrangement(contents));
        QCOMPARE(model.rowCount(), static_cast<int>(contents.entries.front().children.size()));
        for (int row = 0; row < model.rowCount(); ++row) {
            const QModelIndex name = model.index(row, DriveModel::name_column);
            QVERIFY2(!name.data(Qt::DecorationRole).value<QIcon>().isNull(), qPrintable(name.data().toString()));
        }
        // Left unanswered, so that the drive is still being opened when UDisks goes away.
        m_drives->answers_mounts = false;
        m_drives->plug_in(m_files.path(), u"MUSIC"_s);
        choose_drive(m_files.path());
        QVERIFY(shows(u"Opening MUSIC (32 GB)…"_s));
        QVERIFY(shows_picture());
        const auto* drive_box = m_window->findChild<QComboBox*>();
        QVERIFY(!drive_box->itemIcon(drive_box->currentIndex()).isNull());
    }

    // Help > Manual opens the website's manual page in the browser, in the window's language; Help > Website opens
    // the site's home page. With no browser to open it, the program says the page's address.
    void help_menu_opens_the_manual_online() {
        QCOMPARE(manual::url_for(u"en"_s), QUrl(u"https://tidystick.marekcupak.com/manual/"_s));
        QCOMPARE(manual::url_for(u"sk"_s), QUrl(u"https://tidystick.marekcupak.com/sk/manual/"_s));
        QCOMPARE(manual::url_for(u"de"_s), QUrl(u"https://tidystick.marekcupak.com/de/manual/"_s));

        // The menu's entry hands the browser the manual page in the window's language.
        QList<QUrl> opened;
        const auto reset_opener = qScopeGuard([] { manual::set_opener({}); });
        manual::set_opener([&opened](const QUrl& url) {
            opened << url;
            return true;
        });
        auto* manual_item = m_window->findChild<QAction*>(u"manualItem"_s);
        QVERIFY(manual_item);
        QCOMPARE(manual_item->shortcut(), QKeySequence(QKeySequence::HelpContents));
        manual_item->trigger();
        const QUrl page = manual::url_for(installed_ui_language());
        QCOMPARE(opened, QList<QUrl>{page});

        // The website entry opens only the site.
        opened.clear();
        auto* website_item = m_window->findChild<QAction*>(u"websiteItem"_s);
        QVERIFY(website_item);
        website_item->trigger();
        QCOMPARE(opened, QList<QUrl>{QUrl(u"https://tidystick.marekcupak.com"_s)});

        // No browser opens the page: the message names its address.
        manual::set_opener([](const QUrl&) { return false; });
        bool failure_named_the_address = false;
        // A context of the test's own, so a timer left unfired cannot reach this test's locals after it returns.
        const QObject answer_context;
        QTimer::singleShot(0, &answer_context, [&failure_named_the_address, &page] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                failure_named_the_address = box->text().contains(page.toString());
                box->accept();
            }
        });
        manual_item->trigger();
        QVERIFY(failure_named_the_address);
    }

    // The About box's website link opens the site through the manual's opener, and a failure to open it says where the
    // site is.
    void the_about_dialogs_website_link_opens_the_site() {
        const QString site_address = QString::fromLatin1(manual::website_url);
        QList<QUrl> opened;
        const auto reset_opener = qScopeGuard([] { manual::set_opener({}); });
        manual::set_opener([&opened](const QUrl& url) {
            opened << url;
            return true;
        });
        const AboutDialog about;
        auto* website = about.findChild<QLabel*>(u"websiteLabel"_s);
        QVERIFY(website);
        QVERIFY(website->text().contains(u"<a href=\""_s + site_address + u"\">"_s));
        QVERIFY(!website->openExternalLinks());
        QMetaObject::invokeMethod(website, "linkActivated", Qt::DirectConnection, Q_ARG(QString, site_address));
        QCOMPARE(opened, QList<QUrl>{QUrl(site_address)});

        manual::set_opener([](const QUrl&) { return false; });
        bool failure_named_the_site = false;
        // A context of the test's own, so a timer left unfired cannot reach this test's locals after it returns.
        const QObject answer_context;
        QTimer::singleShot(0, &answer_context, [&failure_named_the_site, &site_address] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                failure_named_the_site = box->text().contains(site_address);
                box->accept();
            }
        });
        QMetaObject::invokeMethod(website, "linkActivated", Qt::DirectConnection, Q_ARG(QString, site_address));
        QVERIFY(failure_named_the_site);
    }

    // The line that points at the manual's Privacy section is in the box (the manual's statements are checked by
    // privacy_check.py and privacy_sources_check.py).
    void the_about_dialog_says_it_works_offline() {
        const AboutDialog about;
        auto* privacy = about.findChild<QLabel*>(u"privacyLabel"_s);
        QVERIFY(privacy);
        QVERIFY(privacy->text().contains(u"works offline"_s));
        QVERIFY(privacy->text().contains(u"only the manual is on the website"_s));
        QVERIFY(privacy->text().contains(u"Privacy"_s));
    }

    // "Version history" stands between "Show the licence" and "Close", whatever the desktop's button layout does. Each
    // of the two opens a window of its own over the About window, which keeps its size.
    void the_about_dialogs_texts_open_in_windows_of_their_own_data() {
        QTest::addColumn<QString>("button");
        QTest::addColumn<QString>("title");
        QTest::addColumn<QString>("text_name");
        QTest::addColumn<QString>("start");
        QTest::addColumn<QString>("end");
        QTest::newRow("licence") << u"showLicence"_s << u"Licence"_s << u"licenceText"_s << u"GNU GENERAL PUBLIC LICENSE"_s
                                 << u"why-not-lgpl"_s;
        // Rich text, the newest version at the top and the first one at the end.
        QTest::newRow("history") << u"showHistory"_s << u"Version history"_s << u"versionHistory"_s
                                 << u"What changed in each release, newest first"_s << u"English, Slovak and German."_s;
    }

    void the_about_dialogs_texts_open_in_windows_of_their_own() {
        QFETCH(const QString, button);
        QFETCH(const QString, title);
        QFETCH(const QString, text_name);
        QFETCH(const QString, start);
        QFETCH(const QString, end);
        AboutDialog about;
        about.show();
        QVERIFY(QTest::qWaitForWindowExposed(&about));
        auto* show_licence = about.findChild<QPushButton*>(u"showLicence"_s);
        auto* show_history = about.findChild<QPushButton*>(u"showHistory"_s);
        auto* close = about.findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Close);
        QVERIFY(show_licence && show_history && close);
        const auto left = [&about](const QWidget* widget) { return widget->mapTo(&about, QPoint()).x(); };
        QVERIFY(left(show_licence) < left(show_history));
        QVERIFY(left(show_history) < left(close));
        QVERIFY(qobject_cast<QPushButton*>(close)->isDefault());
        const QSize size = about.size();
        auto* opener = about.findChild<QPushButton*>(button);

        opener->click();
        auto* text = about.findChild<QTextBrowser*>(text_name);
        QVERIFY(text);
        const QWidget* window = text->window();
        QVERIFY(window != &about);
        QVERIFY(window->isVisible());
        QCOMPARE(window->windowModality(), Qt::WindowModal);
        QCOMPARE(window->windowTitle(), title);
        QCOMPARE(text->accessibleName(), title);
        QVERIFY(text->isReadOnly());
        QVERIFY(text->textInteractionFlags().testFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard));
        const QString shown = text->toPlainText();
        QVERIFY(shown.trimmed().startsWith(start));
        QVERIFY(shown.contains(end));
        QVERIFY(!shown.contains(u"<li>"_s));
        QTRY_VERIFY(text->verticalScrollBar()->maximum() > 0);
        QCOMPARE(text->verticalScrollBar()->value(), 0);
        QCOMPARE(about.size(), size);
        QVERIFY(opener->isEnabled());

        // Escape closes it; opened again, it is at the top again.
        text->verticalScrollBar()->setValue(text->verticalScrollBar()->maximum());
        QTest::keyClick(text, Qt::Key_Escape);
        QTRY_VERIFY(!window->isVisible());
        QVERIFY(about.isVisible());
        QCOMPARE(about.size(), size);
        opener->click();
        QVERIFY(window->isVisible());
        QCOMPARE(text->verticalScrollBar()->value(), 0);
        window->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Close)->click();
        QVERIFY(!window->isVisible());
        QCOMPARE(about.size(), size);
    }

    // The licence the About dialog's "Show the licence" button reads is compiled in and not empty: a build that lost
    // it would show an empty box there without any error.
    void the_licence_resource_of_the_about_dialog_opens_and_is_not_empty() {
        constexpr QLatin1StringView licence_resource(":/tidystick/LICENSE");
        constexpr QLatin1StringView licence_heading("GNU GENERAL PUBLIC LICENSE");
        QFile file(licence_resource);
        QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(file.errorString()));
        const QByteArray licence = file.readAll();
        QVERIFY(!licence.isEmpty());
        QVERIFY(licence.contains(licence_heading));
    }

    void says_why_a_drive_is_locked_data() {
        QTest::addColumn<DriveReason>("reason");
        QTest::addColumn<QString>("text");
        QTest::newRow("image") << DriveReason::boot_image << u"starts a computer"_s;
        QTest::newRow("partition") << DriveReason::boot_partition << u"starts a computer"_s;
        QTest::newRow("other") << DriveReason::other_file_system << u"players do not read"_s;
        QTest::newRow("none") << DriveReason::no_file_system << u"empty or cannot be read"_s;
        QTest::newRow("slider") << DriveReason::write_protected << u"small slider"_s;
        QTest::newRow("read-only") << DriveReason::mounted_read_only << u"damaged"_s;
    }

    void says_why_a_drive_is_locked() {
        QFETCH(const DriveReason, reason);
        QFETCH(const QString, text);
        m_drives->plug_in(u"/nowhere"_s, {}, reason, DriveState::locked);
        QVERIFY(shows(u"Verbatim STORE N GO (32 GB) is left as it is"_s));
        QVERIFY(shows_part(text));
        QVERIFY(button(u"Eject"_s)->isEnabled());
        QVERIFY(!button(u"Write"_s)->isEnabled());
        m_drives->pull_out(u"/nowhere"_s);
        QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
    }

    void says_that_a_locked_drive_needs_a_password() {
        for (const auto& file_system : {u"crypto_LUKS"_s, u"BitLocker"_s}) {
            m_drives->plug_in(u"/nowhere"_s, {}, DriveReason::other_file_system, DriveState::locked);
            m_drives->drives[0].file_system = file_system;
            choose_drive(u"/nowhere"_s);
            QVERIFY(shows_part(u"protected by a password"_s));
            m_drives->pull_out(u"/nowhere"_s);
        }
    }

    void says_that_another_user_has_the_drive_open() {
        m_drives->mount_error = DriveError::other_user;
        m_drives->plug_in(u"/nowhere"_s, u"MUSIC"_s);
        QTRY_VERIFY(shows(u"MUSIC (32 GB) could not be opened"_s));
        QVERIFY(shows_part(u"Another user of this computer"_s));
        QVERIFY(!button(u"Write"_s)->isEnabled());
    }

    // The drive may be open in another program all the same: the user is not told to take it out.
    void a_drive_not_opened_for_want_of_udisks_is_only_read_again() {
        m_drives->mount_error = DriveError::no_service;
        m_drives->plug_in(u"/nowhere"_s, u"MUSIC"_s);
        QTRY_VERIFY(shows(u"MUSIC (32 GB) could not be opened"_s));
        QVERIFY(shows_part(u"Press “Read again”"_s));
        QVERIFY(!shows_part(u"Take it out"_s));
        QCOMPARE(message_buttons(), QStringList{u"Read again"_s});
    }

    // Nothing is told against the drive, so erasing it is not offered.
    void a_drive_the_system_has_no_driver_for_is_not_called_damaged() {
        m_drives->mount_error = DriveError::no_driver;
        m_drives->plug_in(u"/nowhere"_s, u"MUSIC"_s);
        QTRY_VERIFY(shows(u"MUSIC (32 GB) could not be opened"_s));
        QVERIFY(shows_part(u"restart the computer and try again"_s));
        QVERIFY(!shows_part(u"damaged"_s));
        QCOMPARE(message_buttons(), QStringList{u"Read again"_s});
        QVERIFY(!prepare_action()->isEnabled());
    }

    void lists_hard_disks_only_when_asked() {
        m_drives->plug_in_disk(u"/disk"_s, u"BACKUP"_s);
        QCOMPARE(listed_drives(), QStringList());
        QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
        QVERIFY(shows_part(u"Not shown, as it may be an external hard disk: BACKUP (32 GB)"_s));
        QVERIFY(!show_disks()->isChecked());
        show_disks()->trigger();
        QCOMPARE(listed_drives(), QStringList{u"/disk"_s});
        // Opened by no one but the user.
        QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
        QVERIFY(shows_part(u"only when you choose it"_s));
        QVERIFY(m_drives->mounts.isEmpty());
        choose_drive(u"/disk"_s);
        QCOMPARE(m_drives->mounts, QStringList{u"/disk"_s});
        m_drives->drives[0].label.clear();
        m_drives->drives[0].maker.clear();
        m_drives->drives[0].model.clear();
        show_disks()->trigger();
        QVERIFY(shows_part(u"External hard disk (32 GB)"_s));
        QCOMPARE(listed_drives(), QStringList());
        QVERIFY(shows_part(u"Not shown"_s));
        // The next start has it off again.
        show_disks()->trigger();
        m_window = std::make_unique<MainWindow>(*m_drives);
        QVERIFY(!show_disks()->isChecked());
        QCOMPARE(listed_drives(), QStringList());
    }

    void a_hard_disk_takes_no_one_s_place() {
        m_drives->plug_in(u"/stick"_s, u"MUSIC"_s, DriveReason::write_protected, DriveState::locked);
        m_drives->plug_in_disk(u"/disk"_s, u"BACKUP"_s);
        show_disks()->trigger();
        QVERIFY(shows(u"MUSIC (32 GB) is left as it is"_s));
        m_drives->pull_out(u"/stick"_s);
        QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
        QVERIFY(m_drives->mounts.isEmpty());
        m_drives->plug_in(u"/stick"_s, u"MUSIC"_s, DriveReason::write_protected, DriveState::locked);
        QVERIFY(shows(u"MUSIC (32 GB) is left as it is"_s));
    }

    void a_hard_disk_of_another_system_stays_locked() {
        m_drives->plug_in_disk(u"/disk"_s, u"BACKUP"_s);
        m_drives->drives[0].state = DriveState::locked;
        m_drives->drives[0].reason = DriveReason::other_file_system;
        show_disks()->trigger();
        choose_drive(u"/disk"_s);
        QVERIFY(shows(u"BACKUP (32 GB) is left as it is"_s));
        QVERIFY(m_drives->mounts.isEmpty());
    }

    void says_why_a_drive_does_not_open() {
        m_drives->mount_error = DriveError::damaged;
        m_drives->plug_in(u"/nowhere"_s, u"MUSIC"_s);
        QTRY_VERIFY(shows_part(u"may be damaged"_s));
        // A folder that is no FAT drive.
        m_drives->mount_error.reset();
        m_drives->plug_in(m_files.path(), u"OTHER"_s);
        choose_drive(m_files.path());
        QTRY_VERIFY(shows_part(u"not on a USB stick"_s));
    }

    void says_when_a_locked_drive_is_not_ejected() {
        m_drives->eject_error = DriveError::busy;
        m_drives->plug_in(u"/nowhere"_s, {}, DriveReason::write_protected, DriveState::locked);
        press(u"Eject"_s);
        QTRY_VERIFY(shows_part(u"do not unplug it yet"_s));
    }

    // Whatever keeps a drive from being ejected, it is still in use.
    void an_eject_that_was_refused_says_not_to_unplug_it() {
        for (const DriveError error : {DriveError::busy, DriveError::system_use, DriveError::other_user,
                                       DriveError::not_allowed, DriveError::cancelled, DriveError::no_service, DriveError::failed}) {
            QVERIFY2(eject_error_text(error).contains(u"do not unplug it yet"_s), qPrintable(eject_error_text(error)));
        }
    }

    void a_drive_pulled_out_while_it_opens_leaves_nothing() {
        m_drives->plug_in(m_files.path(), u"MUSIC"_s);
        QTRY_VERIFY(!m_drives->drives.constFirst().mount_point.isEmpty());
        m_drives->pull_out(m_files.path());
        QTest::qWait(short_wait_milliseconds);
        QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
    }

    void comes_back_to_a_drive_that_still_opens() {
        m_drives->answers_mounts = false;
        m_drives->plug_in(u"/one"_s, u"ONE"_s);
        m_drives->plug_in(u"/two"_s, u"TWO"_s);
        choose_drive(u"/two"_s);
        choose_drive(u"/one"_s);
        QCOMPARE(m_drives->mounts, (QStringList{u"/one"_s, u"/two"_s}));
        // The window is back on the first one.
        QCOMPARE(m_window->findChild<QComboBox*>()->currentData().toString(), u"/one"_s);
    }

    void comes_back_to_the_first_drive_when_the_second_is_pulled() {
        m_drives->plug_in(u"/one"_s, u"ONE"_s, DriveReason::boot_image, DriveState::locked);
        m_drives->plug_in(u"/two"_s, u"TWO"_s, DriveReason::boot_image, DriveState::locked);
        QVERIFY(shows(u"ONE (32 GB) is left as it is"_s));
        choose_drive(u"/two"_s);
        QVERIFY(shows(u"TWO (32 GB) is left as it is"_s));
        m_drives->pull_out(u"/two"_s);
        QVERIFY(shows(u"ONE (32 GB) is left as it is"_s));
    }

    void a_locked_drive_offers_to_be_prepared_data() {
        QTest::addColumn<DriveReason>("reason");
        QTest::addColumn<bool>("write_protected");
        QTest::newRow("image") << DriveReason::boot_image << false;
        QTest::newRow("partition") << DriveReason::boot_partition << false;
        QTest::newRow("other") << DriveReason::other_file_system << false;
        QTest::newRow("none") << DriveReason::no_file_system << false;
        QTest::newRow("read-only") << DriveReason::mounted_read_only << false;
        QTest::newRow("slider") << DriveReason::write_protected << true;
        QTest::newRow("image on a locked card") << DriveReason::boot_image << true;
    }

    void a_locked_drive_offers_to_be_prepared() {
        QFETCH(const DriveReason, reason);
        QFETCH(const bool, write_protected);
        m_drives->plug_in(u"/nowhere"_s, {}, reason, DriveState::locked);
        m_drives->drives[0].write_protected = write_protected;
        choose_drive(u"/nowhere"_s);
        QCOMPARE(shows_part(u"Or prepare this one"_s), !write_protected);
        // The page's one action.
        QCOMPARE(message_buttons(), (QStringList{write_protected ? u"Read again"_s : u"Prepare for player…"_s}));
        QCOMPARE(prepare_action()->isEnabled(), !write_protected);
    }

    void a_drive_that_does_not_open_offers_to_be_prepared_when_damaged() {
        m_drives->mount_error = DriveError::other_user;
        m_drives->plug_in(u"/nowhere"_s, u"MUSIC"_s);
        QTRY_COMPARE(message_buttons(), QStringList{u"Read again"_s});
        QVERIFY(!prepare_action()->isEnabled());
        m_drives->mount_error = DriveError::damaged;
        press(u"Read again"_s);
        QTRY_COMPARE(message_buttons(), (QStringList{u"Read again"_s, u"Prepare for player…"_s}));
    }

    void prepares_a_locked_drive() {
        make_source(u"one"_s, "12345");
        make_source(u"two"_s, "12345");
        plug_in_locked(DriveReason::mounted_read_only);
        in_dialog([](const PrepareDialog& dialog) {
            QVERIFY(says(dialog, u"Everything on it will be erased"_s));
            QVERIFY(says(dialog, u"Verbatim STORE N GO, 32"_s));
            QVERIFY(says(dialog, u"2 files, 10 bytes"_s));
            QVERIFY(says(dialog, u"one"_s));
            QVERIFY(dialog.findChild<QLineEdit*>(u"typed"_s) == nullptr);
            QCOMPARE(erase(dialog)->text(), u"Erase 2 files"_s);
            QVERIFY(!erase(dialog)->isDefault());
            type(dialog, u"label"_s, u"Piesňe 1/2 a ďalšie"_s);
            QCOMPARE(dialog.findChild<QLineEdit*>(u"label"_s)->text(), u"PIESNE 12 "_s);
            erase(dialog)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_COMPARE(m_drives->prepares, QStringList{from()});
        QCOMPARE(m_drives->last_preparation.label, u"PIESNE 12"_s);
        QCOMPARE(m_drives->last_preparation.file_system, FileSystemKind::fat);
        // Opened right away.
        QTRY_COMPARE(m_drives->mounts, QStringList{from()});
        QVERIFY(QFile::exists(from() + u"/one"_s));
    }

    void prepares_for_large_files() {
        plug_in_locked(DriveReason::mounted_read_only);
        in_dialog([](const PrepareDialog& dialog) {
            auto* box = dialog.findChild<QCheckBox*>();
            QVERIFY(!box->isVisible());
            QCOMPARE(erase(dialog)->text(), u"Prepare"_s);
            button_in(dialog, u"Advanced"_s)->click();
            QVERIFY(box->isVisible());
            QVERIFY(says(dialog, u"Some players do not read"_s));
            box->click();
            erase(dialog)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_COMPARE(m_drives->prepares.size(), 1);
        QCOMPARE(m_drives->last_preparation.file_system, FileSystemKind::exfat);
    }

    void a_name_is_typed_before_it_is_erased_data() {
        QTest::addColumn<DriveReason>("reason");
        QTest::addColumn<int>("partitions");
        QTest::addColumn<bool>("disk");
        QTest::addColumn<bool>("typed");
        QTest::addColumn<QString>("text");
        constexpr int several = 2;
        QTest::newRow("plain") << DriveReason::mounted_read_only << 1 << false << false << u"Erase 1 file"_s;
        QTest::newRow("image") << DriveReason::boot_image << 1 << false << true << u"Erase 1 file"_s;
        QTest::newRow("boot partition") << DriveReason::boot_partition << 1 << false << true << u"Erase 1 file"_s;
        QTest::newRow("other") << DriveReason::other_file_system << 1 << false << true << u"Erase 1 file"_s;
        QTest::newRow("none") << DriveReason::no_file_system << 1 << false << true << u"Erase 1 file"_s;
        QTest::newRow("parts") << DriveReason::mounted_read_only << several << false << true << u"Erase everything"_s;
        QTest::newRow("disk") << DriveReason::mounted_read_only << 1 << true << true << u"Erase 1 file"_s;
    }

    void a_name_is_typed_before_it_is_erased() {
        QFETCH(const DriveReason, reason);
        QFETCH(const int, partitions);
        QFETCH(const bool, disk);
        QFETCH(const bool, typed);
        QFETCH(const QString, text);
        make_source(u"one"_s, "1");
        plug_in_locked(reason, [&](Drive& drive) {
            drive.partitions = partitions;
            drive.others = QList<OtherPart>(partitions - 1);
            drive.kind = disk ? DriveKind::disk : DriveKind::stick;
        });
        in_dialog([&](const PrepareDialog& dialog) {
            QCOMPARE(erase(dialog)->text(), text);
            QCOMPARE(erase(dialog)->isEnabled(), !typed);
            if (typed) {
                QVERIFY(says(dialog, u"type its name:\nVerbatim STORE N GO"_s));
                type(dialog, u"typed"_s, u"Verbatim"_s);
                QVERIFY(!erase(dialog)->isEnabled());
                type(dialog, u"typed"_s, u" verbatim store n go"_s);
            }
            QVERIFY(erase(dialog)->isEnabled());
            erase(dialog)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_COMPARE(m_drives->prepares.size(), 1);
    }

    void a_damaged_drive_is_prepared_after_its_name() {
        m_drives->mount_error = DriveError::damaged;
        m_drives->plug_in(u"/nowhere"_s, u"PHOTOS"_s);
        QTRY_VERIFY(message_buttons().contains(u"Prepare for player…"_s));
        in_dialog([](const PrepareDialog& dialog) {
            QCOMPARE(erase(dialog)->text(), u"Erase everything"_s);
            QVERIFY(!erase(dialog)->isEnabled());
            type(dialog, u"typed"_s, u"PHOTOS"_s);
            QVERIFY(erase(dialog)->isEnabled());
            erase(dialog)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
        QTRY_COMPARE(m_drives->prepares.size(), 1);
    }

    void boot_files_on_one_open_read_only_want_its_name() {
        const fs::path boot = fs::path(from().toStdString()) / "EFI" / "BOOT";
        fs::create_directories(boot);
        on_image::make_file(boot / "BOOTX64.EFI", 1);
        plug_in_locked(DriveReason::mounted_read_only);
        in_dialog([](const PrepareDialog& dialog) {
            QVERIFY(says(dialog, u"It starts a computer"_s));
            QVERIFY(!erase(dialog)->isEnabled());
            button_in(dialog, u"Cancel"_s)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
    }

    void a_marked_one_open_read_only_wants_its_name() {
        make_source(u"one"_s, "1");
        plug_in_locked(DriveReason::mounted_read_only, [](Drive& drive) { drive.marked_active = true; });
        in_dialog([](const PrepareDialog& dialog) {
            QVERIFY(says(dialog, u"It is marked"_s));
            QVERIFY(!erase(dialog)->isEnabled());
            button_in(dialog, u"Cancel"_s)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
    }

    void names_every_other_part() {
        plug_in_locked(DriveReason::mounted_read_only, [](Drive& drive) {
            for (const auto& label : {u"one"_s, u"two"_s, u"three"_s, u"photos"_s, u"  "_s, u"\U0001F3B5 songs"_s}) {
                drive.others.append({.label = label, .file_system = u"ext4"_s, .size = 1});
            }
        });
        in_dialog([](const PrepareDialog& dialog) {
            QVERIFY(says(dialog, u"“photos”"_s));
            QVERIFY(says(dialog, u"without a name, “\U0001F3B5 songs”"_s));
            button_in(dialog, u"Cancel"_s)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
    }

    void any_name_can_be_typed_data() {
        QTest::addColumn<QString>("label");
        QTest::addColumn<QString>("typed");
        QTest::newRow("spaces") << u" \u00a0"_s << u"Verbatim STORE N GO"_s;
        QTest::newRow("not printable") << u"A\u0001"_s << u"Verbatim STORE N GO"_s;
        QTest::newRow("accents apart") << u"Za\u0301lohy"_s << u"z\u00e1lohy"_s;
    }

    void any_name_can_be_typed() {
        QFETCH(const QString, label);
        QFETCH(const QString, typed);
        plug_in_locked(DriveReason::other_file_system, [&label](Drive& drive) { drive.label = label; });
        in_dialog([&typed](const PrepareDialog& dialog) {
            QVERIFY(!erase(dialog)->isEnabled());
            type(dialog, u"typed"_s, typed);
            QVERIFY(erase(dialog)->isEnabled());
            button_in(dialog, u"Cancel"_s)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
    }

    void a_fixed_word_is_typed_when_a_latin1_keyboard_cannot_type_the_name_data() {
        QTest::addColumn<QString>("label");
        QTest::addColumn<QString>("maker");
        QTest::newRow("cjk") << u"上海"_s << QString();
        QTest::newRow("cyrillic") << u"Москва"_s << QString();
        // Two UTF-16 units each; the name is not taken for one nobody can read, which gives way to the maker and model.
        QTest::newRow("beyond the bmp") << u"A\U00020000"_s << QString();
        QTest::newRow("emoji") << u"\U0001F3B5"_s << QString();
        QTest::newRow("not printable, a maker beyond Latin-1") << u"A\u0001"_s << u"Maker\U00020000"_s;
        // A symbol no Latin-1 keyboard types either.
        QTest::newRow("music note") << u"MUSIC \u266B"_s << QString();
        QTest::newRow("typographic quotes") << u"“Piesne”"_s << QString();
        // A decomposed mark whose letter composes beyond Latin-1 (a + ogonek folds to ą).
        QTest::newRow("decomposed ogonek") << u"a\u0328"_s << QString();
    }

    void a_fixed_word_is_typed_when_a_latin1_keyboard_cannot_type_the_name() {
        QFETCH(const QString, label);
        QFETCH(const QString, maker);
        plug_in_locked(DriveReason::other_file_system, [&](Drive& drive) {
            drive.label = label;
            if (!maker.isEmpty()) {
                drive.maker = maker;
                drive.model.clear();
            }
        });
        in_dialog([&label](const PrepareDialog& dialog) {
            QVERIFY(says(dialog, u"Name now:"_s));
            QVERIFY(says(dialog, label));
            QVERIFY(!says(dialog, u"type its name:"_s));
            QVERIFY(says(dialog, u"type TIDYSTICK:"_s));
            QVERIFY(!erase(dialog)->isEnabled());
            type(dialog, u"typed"_s, label);
            QVERIFY(!erase(dialog)->isEnabled());
            type(dialog, u"typed"_s, u"tidystick"_s);
            QVERIFY(erase(dialog)->isEnabled());
            button_in(dialog, u"Cancel"_s)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
    }

    void the_question_is_answered_by_the_keyboard() {
        plug_in_locked(DriveReason::mounted_read_only);
        in_dialog([](const PrepareDialog& dialog) {
            auto* advanced = button_in(dialog, u"Advanced"_s);
            advanced->setFocus();
            QTest::keyClick(advanced, Qt::Key_Return);
            QVERIFY(dialog.isVisible());
            QVERIFY(dialog.findChild<QCheckBox*>()->isVisible());
            // In the field Enter erases nothing.
            auto* label = dialog.findChild<QLineEdit*>(u"label"_s);
            label->setFocus();
            QTest::keyClick(label, Qt::Key_Return);
            QVERIFY(!dialog.isVisible());
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
        // An accepted question would count the drive once more, and the window would be at work.
        QTRY_VERIFY(!is_working());
        QVERIFY(m_drives->prepares.isEmpty());
    }

    void a_hard_disk_not_shown_is_not_prepared() {
        m_drives->plug_in_disk(u"/disk"_s, u"BACKUP"_s);
        QVERIFY(!prepare_action()->isEnabled());
        show_disks()->trigger();
        QVERIFY(!prepare_action()->isEnabled());
        m_drives->drives[0].state = DriveState::locked;
        m_drives->drives[0].reason = DriveReason::other_file_system;
        choose_drive(u"/disk"_s);
        QVERIFY(prepare_action()->isEnabled());
        show_disks()->trigger();
        QVERIFY(!prepare_action()->isEnabled());
    }

    void what_cannot_be_counted_is_everything() {
        m_drives->plug_in(u"/nowhere"_s, u"SECRET"_s, DriveReason::other_file_system, DriveState::locked);
        in_dialog([](const PrepareDialog& dialog) {
            QVERIFY(says(dialog, u"cannot be listed here"_s));
            QCOMPARE(erase(dialog)->text(), u"Erase everything"_s);
            type(dialog, u"typed"_s, u"SECRET"_s);
            erase(dialog)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_COMPARE(m_drives->prepares.size(), 1);
    }

    void asks_again_when_something_was_added_meanwhile() {
        make_source(u"one"_s, "1");
        plug_in_locked(DriveReason::mounted_read_only);
        in_dialog([this](const PrepareDialog& dialog) {
            QVERIFY(!says(dialog, u"changed meanwhile"_s));
            make_source(u"two"_s, "2");
            type(dialog, u"label"_s, u"NEW"_s);
            in_dialog([](const PrepareDialog& again) {
                QVERIFY(says(again, u"changed meanwhile"_s));
                QCOMPARE(erase(again)->text(), u"Erase 2 files"_s);
                QCOMPARE(again.findChild<QLineEdit*>(u"label"_s)->text(), u"NEW"_s);
                button_in(again, u"Cancel"_s)->click();
            });
            erase(dialog)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
        QTRY_VERIFY(button(u"Eject"_s)->isEnabled());
        QVERIFY(m_drives->prepares.isEmpty());
    }

    void a_drive_pulled_out_closes_the_question() {
        plug_in_locked(DriveReason::boot_image);
        in_dialog([this](const PrepareDialog& dialog) {
            m_drives->pull_out(from());
            QVERIFY(!dialog.isVisible());
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(shows(u"Plug in a USB stick or an SD card"_s));
        QVERIFY(m_drives->prepares.isEmpty());
    }

    void a_medium_swapped_under_the_question_closes_it_data() {
        QTest::addColumn<bool>("another");
        QTest::newRow("another volume id") << true;
        QTest::newRow("counted anew") << false;
    }

    // The drive's id stays, as UDisks sees nothing of a quick swap.
    void a_medium_swapped_under_the_question_closes_it() {
        QFETCH(const bool, another);
        plug_in_locked(DriveReason::boot_image);
        in_dialog([this, another](const PrepareDialog& dialog) {
            count_anew(another);
            QVERIFY(!dialog.isVisible());
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
        QVERIFY(shows_part(u"is left as it is"_s));
        QVERIFY(m_drives->prepares.isEmpty());
        // The one there now is asked about anew.
        in_dialog([](const PrepareDialog& dialog) { button_in(dialog, u"Cancel"_s)->click(); });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
    }

    // A card locked by its switch, put back open so fast that UDisks saw nothing of it.
    void a_locked_drive_counted_anew_is_opened_once_it_is_free() {
        plug_in_locked(DriveReason::write_protected);
        QVERIFY(m_drives->mounts.isEmpty());
        Drive& drive = m_drives->drives[0];
        drive.state = DriveState::usable;
        drive.reason = DriveReason::none;
        drive.write_protected = false;
        count_anew(false);
        QTRY_COMPARE(m_drives->mounts, QStringList{from()});
    }

    // ---- Renaming a drive ----

    // The question itself, without a window.
    void the_rename_question_takes_what_a_fat_name_holds() {
        Drive drive;
        drive.label = u"OLD"_s;
        const RenameDriveDialog dialog(drive, FileSystemKind::fat);
        QCOMPARE(dialog.windowTitle(), u"Rename drive"_s);
        QVERIFY(says(dialog, u"Give OLD a new name. Its files stay as they are."_s));
        QVERIFY(says(dialog, u"at most 11 letters and digits"_s));
        QVERIFY(!rename_button(dialog)->isEnabled());
        // Until the field is edited, Cancel is the default button, so an unasked Enter renames nothing.
        QVERIFY(!rename_button(dialog)->isDefault());
        QVERIFY(cancel_button(dialog)->isDefault());
        name_field(dialog)->clear();
        // The field is edited now, so Rename is the default button.
        QVERIFY(rename_button(dialog)->isDefault());
        QVERIFY(!cancel_button(dialog)->isDefault());
        // As pasted: the keyboard of a test has no accents.
        name_field(dialog)->insert(u"Piesne 1/2 a ďalšie"_s);
        // The field takes eleven characters, then what the file system holds of them.
        QCOMPARE(name_field(dialog)->text(), u"PIESNE 12 "_s);
        QCOMPARE(dialog.label(), u"PIESNE 12"_s);
        QVERIFY(rename_button(dialog)->isEnabled());
        QVERIFY(rename_button(dialog)->isDefault());
    }

    void the_rename_question_takes_what_an_exfat_name_holds() {
        Drive drive;
        drive.label = u"OLD"_s;
        const RenameDriveDialog dialog(drive, FileSystemKind::exfat);
        QVERIFY(says(dialog, u"at most 11 characters"_s));
        name_field(dialog)->clear();
        name_field(dialog)->insert(u"Ťažké a/b: 0123456789"_s);
        QCOMPARE(name_field(dialog)->text(), u"Ťažké ab "_s);
        QCOMPARE(dialog.label(), u"Ťažké ab"_s);
    }

    void the_rename_question_allows_no_name_and_no_change() {
        Drive drive;
        drive.label = u"system-boot"_s;
        const RenameDriveDialog dialog(drive, FileSystemKind::fat);
        // The field shows it as the file system holds it: in capitals, which is no other name.
        QCOMPARE(name_field(dialog)->text(), u"SYSTEM-BOOT"_s);
        QVERIFY(!rename_button(dialog)->isEnabled());
        QVERIFY(cancel_button(dialog)->isDefault());
        name_field(dialog)->setText(u"OTHER"_s);
        QVERIFY(rename_button(dialog)->isEnabled());
        QVERIFY(rename_button(dialog)->isDefault());
        name_field(dialog)->setText(u"system-boot"_s);
        QVERIFY(!rename_button(dialog)->isEnabled());
        QVERIFY(rename_button(dialog)->isDefault());
        name_field(dialog)->clear();
        QCOMPARE(dialog.label(), QString());
        QVERIFY(rename_button(dialog)->isEnabled());
        // A name this program cannot write can still be cleared or cleaned.
        Drive japanese;
        japanese.label = u"日本"_s;
        const RenameDriveDialog foreign(japanese, FileSystemKind::fat);
        QCOMPARE(name_field(foreign)->text(), QString());
        QVERIFY(rename_button(foreign)->isEnabled());
        // The field opens cleaned, not edited: Cancel stays the default button, so Enter clears nothing unasked.
        QVERIFY(!rename_button(foreign)->isDefault());
        QVERIFY(cancel_button(foreign)->isDefault());
        // An exFAT name keeps what it has, whatever the script.
        Drive wide;
        wide.label = u"Ｍix ²"_s;
        const RenameDriveDialog kept(wide, FileSystemKind::exfat);
        QCOMPARE(name_field(kept)->text(), wide.label);
        QVERIFY(!rename_button(kept)->isEnabled());
        // A drive without a name: none is no change.
        drive.label.clear();
        const RenameDriveDialog unnamed(drive, FileSystemKind::fat);
        QVERIFY(says(unnamed, u"None"_s));
        QVERIFY(!rename_button(unnamed)->isEnabled());
        name_field(unnamed)->insert(u"music"_s);
        QCOMPARE(unnamed.label(), u"MUSIC"_s);
        QVERIFY(rename_button(unnamed)->isEnabled());
    }

    // A drive with no name of its own is asked by what it is, not by the list's title for it.
    void an_unnamed_drive_is_asked_by_what_it_is() {
        const Drive stick; // no label, maker or model
        const RenameDriveDialog stick_dialog(stick, FileSystemKind::fat);
        QVERIFY(says(stick_dialog, u"Give the stick or card a new name. Its files stay as they are."_s));
        QVERIFY(!says(stick_dialog, u"Give Stick or card"_s));
        QVERIFY(says(stick_dialog, u"None"_s));
        Drive disk;
        disk.kind = DriveKind::disk;
        const RenameDriveDialog disk_dialog(disk, FileSystemKind::exfat);
        QVERIFY(says(disk_dialog, u"Give the external hard disk a new name. Its files stay as they are."_s));
    }

    void image_renames_an_open_drive() {
        plug_in_image({"one"});
        QVERIFY(rename_drive_action()->isEnabled());
        in_rename([](RenameDriveDialog& dialog) {
            QCOMPARE(name_field(dialog)->text(), u"MUSIC"_s);
            name_field(dialog)->clear();
            name_field(dialog)->insert(u"Piesne 1/2 a ďalšie"_s);
            rename_button(dialog)->click();
        });
        rename_drive_action()->trigger();
        QTRY_COMPARE(m_drives->renames, QStringList{m_root + u"=PIESNE 12"_s});
        // The drive is opened again, under its new name and as it was.
        QTRY_COMPARE(m_drives->mounts.size(), 2);
        QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
        QCOMPARE(listed(), u"one"_s);
        QVERIFY(shows_part(u"It is renamed. Its files are as they were."_s));
        QCOMPARE(m_drives->drives.constFirst().label, u"PIESNE 12"_s);
    }

    void image_renames_an_exfat_drive_by_its_own_rules() {
        plug_in_image({"one"});
        m_drives->drives[0].file_system = u"exfat"_s;
        choose_drive(m_root);
        QTRY_VERIFY(rename_drive_action()->isEnabled());
        in_rename([](RenameDriveDialog& dialog) {
            name_field(dialog)->setText(u"Ťažké"_s);
            rename_button(dialog)->click();
        });
        rename_drive_action()->trigger();
        QTRY_COMPARE(m_drives->renames, QStringList{m_root + u"=Ťažké"_s});
    }

    void image_renames_a_drive_to_no_name() {
        plug_in_image({"one"});
        in_rename([](RenameDriveDialog& dialog) {
            name_field(dialog)->clear();
            rename_button(dialog)->click();
        });
        rename_drive_action()->trigger();
        QTRY_COMPARE(m_drives->renames, QStringList{m_root + u"="_s});
    }

    void image_renaming_is_offered_only_where_it_is_safe_data() {
        QTest::addColumn<QString>("file_system");
        QTest::addColumn<DriveReason>("reason");
        QTest::addColumn<bool>("marked");
        QTest::addColumn<bool>("write_protected");
        QTest::addColumn<bool>("boot_file");
        QTest::addColumn<bool>("offered");
        const auto row = [](const char* name, const QString& file_system, DriveReason reason, bool marked,
                            bool write_protected, bool boot_file, bool offered) {
            QTest::newRow(name) << file_system << reason << marked << write_protected << boot_file << offered;
        };
        row("FAT", u"vfat"_s, DriveReason::none, false, false, false, true);
        row("exFAT", u"exfat"_s, DriveReason::none, false, false, false, true);
        row("NTFS", u"ntfs"_s, DriveReason::none, false, false, false, false);
        row("ext4", u"ext4"_s, DriveReason::none, false, false, false, false);
        // Only warned of until it is opened, then locked by its boot file: either way not renamed.
        row("marked", u"vfat"_s, DriveReason::active_partition, true, false, false, false);
        row("marked, no warning", u"vfat"_s, DriveReason::none, true, false, false, false);
        row("boot file", u"vfat"_s, DriveReason::none, false, false, true, false);
        row("slider", u"vfat"_s, DriveReason::none, false, true, false, false);
    }

    void image_renaming_is_offered_only_where_it_is_safe() {
        QFETCH(const QString, file_system);
        QFETCH(const DriveReason, reason);
        QFETCH(const bool, marked);
        QFETCH(const bool, write_protected);
        QFETCH(const bool, boot_file);
        QFETCH(const bool, offered);
        if (boot_file) {
            on_image::make_file(fs::path(m_root.toStdString()) / "bootcode.bin", 1);
        }
        plug_in_image({"one"}, false);
        Drive& drive = m_drives->drives[0];
        drive.file_system = file_system;
        drive.marked_active = marked;
        drive.write_protected = write_protected;
        drive.reason = reason;
        drive.state = reason == DriveReason::none ? DriveState::usable : DriveState::warned;
        choose_drive(m_root);
        QTRY_VERIFY(!shows_part(u"Opening"_s));
        QTest::qWait(short_wait_milliseconds);
        QCOMPARE(rename_drive_action()->isEnabled(), offered);
        // Triggered all the same, with the action forced on: the guard in rename_drive() is what stops it, not
        // QAction running nothing on a disabled action, and a question that opened would be caught by the watchdog.
        if (!offered) {
            rename_drive_action()->setEnabled(true);
            rename_drive_action()->trigger();
        }
        QVERIFY(m_drives->renames.isEmpty());
    }

    void renaming_waits_until_the_drive_is_open() {
        m_drives->answers_mounts = false;
        m_drives->plug_in(from(), u"OLD"_s);
        QTRY_VERIFY(shows_part(u"Opening"_s));
        QVERIFY(!rename_drive_action()->isEnabled());
    }

    void image_asks_about_marks_before_it_renames() {
        plug_in_image({"a"});
        drop({make_source(u"new"_s, "1")}, 0);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        answer_to(u"Rename it without writing them?"_s, u"Cancel"_s);
        rename_drive_action()->trigger();
        // No rename question came with it: the watchdog fails a test on a modal nothing waits for.
        QVERIFY(m_answers.isEmpty());
        answer(u"Do not write them"_s);
        in_rename([](RenameDriveDialog& dialog) { button_in(dialog, u"Cancel"_s)->click(); });
        rename_drive_action()->trigger();
        QTRY_VERIFY(m_rename_steps.isEmpty());
        QVERIFY(m_drives->renames.isEmpty());
    }

    // The drive is no longer one that can be renamed while the marks question is open: the re-check after the
    // question is what stops it, and no rename question opens.
    void image_a_drive_that_cannot_be_renamed_any_more_is_not_renamed() {
        plug_in_image({"a"});
        drop({make_source(u"new"_s, "1")}, 0);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        m_before_answer = [this] {
            m_drives->drives[0].write_protected = true;
            m_drives->announce();
        };
        answer(u"Do not write them"_s);
        rename_drive_action()->trigger();
        QTRY_VERIFY(m_answers.isEmpty());
        // No rename question opens: the watchdog would fail the test on it.
        QVERIFY(m_drives->renames.isEmpty());
        // The marks are kept.
        QCOMPARE(listed(), u"new a"_s);
    }

    void image_stays_open_while_a_drive_is_renamed() {
        m_drives->answers_renames = false;
        plug_in_image({"a"});
        in_rename([](RenameDriveDialog& dialog) {
            name_field(dialog)->setText(u"NEW"_s);
            rename_button(dialog)->click();
        });
        rename_drive_action()->trigger();
        QTRY_COMPARE(m_drives->renames.size(), 1);
        QCOMPARE(m_drives->last_renamed.id, m_root);
        QCOMPARE(m_drives->last_renamed.label, u"MUSIC"_s);
        QVERIFY(shows(u"Renaming MUSIC (32 GB)…"_s));
        QVERIFY(is_working());
        QVERIFY(!button(u"Stop"_s)->isEnabled());
        for (const QString& text : {u"De&lete"_s, u"Re&name"_s, u"Empty the &trash"_s, u"Re&name drive…"_s,
                                    u"&Prepare for player…"_s}) {
            QVERIFY2(!action(text)->isEnabled(), qPrintable(text));
        }
        QVERIFY(!m_window->close());
        emit m_drives->renamed(m_root);
        QVERIFY(!m_window->isVisible());
    }

    // The close that waited for it is off with the failure: the next one asks about marks like any other.
    void image_a_close_during_a_rename_that_fails_is_forgotten() {
        m_drives->answers_renames = false;
        plug_in_image({"a"});
        in_rename([](RenameDriveDialog& dialog) {
            name_field(dialog)->setText(u"NEW"_s);
            rename_button(dialog)->click();
        });
        rename_drive_action()->trigger();
        QTRY_COMPARE(m_drives->renames.size(), 1);
        QVERIFY(!m_window->close());
        emit m_drives->rename_failed(m_root, DriveError::busy);
        stays_open_and_asks_about_marks();
    }

    void image_a_close_during_a_prepare_that_fails_is_forgotten() {
        m_drives->answers_prepares = false;
        plug_in_image({"a"});
        in_dialog([](const PrepareDialog& dialog) { erase(dialog)->click(); });
        press(u"Prepare for player…"_s);
        QTRY_COMPARE(m_drives->prepares.size(), 1);
        QVERIFY(!m_window->close());
        emit m_drives->prepare_failed(m_root, DriveError::busy);
        stays_open_and_asks_about_marks();
    }

    void image_a_drive_pulled_out_closes_the_rename_question() {
        plug_in_image({"a"});
        in_rename([this](RenameDriveDialog& dialog) {
            m_drives->pull_out(m_root);
            QVERIFY(!dialog.isVisible());
        });
        rename_drive_action()->trigger();
        QTRY_VERIFY(shows(u"Plug in a USB stick or an SD card"_s));
        QVERIFY(m_drives->renames.isEmpty());
    }

    void image_a_drive_pulled_out_closes_the_prepare_question() {
        plug_in_image({"a"});
        in_dialog([this](const PrepareDialog& dialog) {
            m_drives->pull_out(m_root);
            QVERIFY(!dialog.isVisible());
        });
        prepare_action()->trigger();
        QTRY_VERIFY(shows(u"Plug in a USB stick or an SD card"_s));
        QVERIFY(m_drives->prepares.isEmpty());
    }

    // A write that went through leaves no marks once it is read back: closing asks nothing. The notice
    // is the one that only a reading back that went through shows; one that fails is told in
    // image_a_write_that_cannot_be_read_back_is_told.
    void image_a_write_that_was_read_back_leaves_no_marks_to_ask_about() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written, in the order of your list. Eject it when you are ready"_s),
                                 wait_milliseconds);
        // The watchdog fails the test on a question.
        QVERIFY(m_window->close());
    }

    void image_says_why_a_drive_was_not_renamed_data() {
        QTest::addColumn<DriveError>("error");
        QTest::addColumn<QString>("text");
        QTest::newRow("busy") << DriveError::busy << u"another program still uses it"_s;
        QTest::newRow("changed") << DriveError::changed << u"not as it was when you were asked"_s;
        QTest::newRow("refused") << DriveError::not_allowed << u"this computer did not allow it"_s;
        QTest::newRow("cancelled") << DriveError::cancelled << u"It was not renamed."_s;
        QTest::newRow("other user") << DriveError::other_user << u"Let them eject it"_s;
        QTest::newRow("locked") << DriveError::locked << u"cannot change this one"_s;
        QTest::newRow("bad name") << DriveError::bad_name << u"cannot hold this name"_s;
        QTest::newRow("failed") << DriveError::failed << u"its name may be as it was"_s;
        QTest::newRow("untouched") << DriveError::untouched << u"It could not be renamed. Take it out"_s;
    }

    void image_says_why_a_drive_was_not_renamed() {
        QFETCH(const DriveError, error);
        QFETCH(const QString, text);
        m_drives->rename_error = error;
        plug_in_image({"a"});
        in_rename([](RenameDriveDialog& dialog) {
            name_field(dialog)->setText(u"NEW"_s);
            rename_button(dialog)->click();
        });
        rename_drive_action()->trigger();
        QTRY_COMPARE(m_drives->renames.size(), 1);
        // Opened again, with the reason on view.
        QTRY_COMPARE(m_drives->mounts.size(), 2);
        QTRY_VERIFY(shows_part(text));
    }

    void image_a_drive_gone_while_it_is_renamed_leaves_nothing() {
        m_drives->rename_error = DriveError::gone;
        plug_in_image({"a"});
        in_rename([](RenameDriveDialog& dialog) {
            name_field(dialog)->setText(u"NEW"_s);
            rename_button(dialog)->click();
        });
        rename_drive_action()->trigger();
        QTRY_VERIFY(shows(u"Not renamed"_s));
        QVERIFY(shows_part(u"taken out while it was being renamed"_s));
    }

    void says_why_a_drive_was_not_prepared_data() {
        QTest::addColumn<DriveError>("error");
        QTest::addColumn<QString>("text");
        QTest::newRow("busy") << DriveError::busy << u"another program still uses it. Nothing was erased"_s;
        QTest::newRow("changed") << DriveError::changed << u"not as it was when you were asked. Nothing was erased"_s;
        QTest::newRow("tool") << DriveError::no_tool << u"dosfstools"_s;
        QTest::newRow("refused") << DriveError::not_allowed << u"did not allow it. Nothing was erased"_s;
        QTest::newRow("cancelled") << DriveError::cancelled << u"Nothing was erased"_s;
        QTest::newRow("other user") << DriveError::other_user << u"Let them eject it"_s;
        QTest::newRow("locked") << DriveError::locked << u"takes no changes"_s;
        QTest::newRow("failed") << DriveError::failed << u"what was on it may be lost"_s;
        QTest::newRow("untouched") << DriveError::untouched << u"Nothing was erased. Take it out"_s;
        QTest::newRow("gone") << DriveError::gone << u"taken out before it was ready"_s;
    }

    void says_why_a_drive_was_not_prepared() {
        QFETCH(const DriveError, error);
        QFETCH(const QString, text);
        m_drives->prepare_error = error;
        plug_in_locked(DriveReason::mounted_read_only);
        in_dialog([](const PrepareDialog& dialog) { erase(dialog)->click(); });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(shows_part(text));
        QVERIFY(prepare_action()->isEnabled() != (error == DriveError::gone));
    }

    void stays_open_while_a_drive_is_prepared() {
        m_drives->answers_prepares = false;
        plug_in_locked(DriveReason::mounted_read_only);
        in_dialog([](const PrepareDialog& dialog) { erase(dialog)->click(); });
        press(u"Prepare for player…"_s);
        QTRY_COMPARE(m_drives->prepares.size(), 1);
        QVERIFY(shows(u"Preparing Verbatim STORE N GO (32 GB)…"_s));
        QVERIFY(!button(u"Stop"_s)->isEnabled());
        // Nothing of the list can be deleted or renamed while the drive is made anew.
        for (const QString& text : {u"De&lete"_s, u"Re&name"_s, u"Empty the &trash"_s}) {
            QVERIFY2(!action(text)->isEnabled(), qPrintable(text));
        }
        QVERIFY(!m_window->close());
        emit m_drives->prepared(from());
        QVERIFY(!m_window->isVisible());
    }

    void image_prepares_the_drive_in_the_window() {
        plug_in_image({"a", "b", "d/", "d/c"});
        in_dialog([](const PrepareDialog& dialog) {
            QCOMPARE(erase(dialog)->text(), u"Erase 3 files"_s);
            QCOMPARE(dialog.findChild<QLineEdit*>(u"label"_s)->text(), u"MUSIC"_s);
            button_in(dialog, u"Cancel"_s)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
        QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
        QVERIFY(m_drives->prepares.isEmpty());
        QCOMPARE(listed(), u"a b d(c)"_s);
        in_dialog([this](const PrepareDialog& dialog) {
            on_image::clear(m_root.toStdString());
            in_dialog([](const PrepareDialog& again) {
                QCOMPARE(erase(again)->text(), u"Prepare"_s);
                erase(again)->click();
            });
            erase(dialog)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(shows_part(u"It is prepared for the player"_s));
        QCOMPARE(listed(), QString());
        QCOMPARE(m_drives->prepares, QStringList{m_root});
        // Opened again right away.
        QTRY_COMPARE(m_drives->mounts.size(), 2);
    }

    void image_asks_about_marks_before_it_prepares() {
        plug_in_image({"a"});
        drop({make_source(u"new"_s, "1")}, 0);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        answer_to(u"Prepare it without writing them?"_s, u"Cancel"_s);
        press(u"Prepare for player…"_s);
        QVERIFY(m_answers.isEmpty());
        answer(u"Do not write them"_s);
        in_dialog([](const PrepareDialog& dialog) { button_in(dialog, u"Cancel"_s)->click(); });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        QCOMPARE(listed(), u"new a"_s);
    }

    // The drive takes no writes any more while the marks question is open: the re-check after the question is
    // what stops it, and no prepare question opens.
    void image_a_drive_that_takes_no_writes_any_more_is_not_prepared() {
        plug_in_image({"a"});
        drop({make_source(u"new"_s, "1")}, 0);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        m_before_answer = [this] {
            m_drives->drives[0].write_protected = true;
            m_drives->announce();
        };
        answer(u"Do not write them"_s);
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_answers.isEmpty());
        // No prepare question opens: the watchdog would fail the test on it.
        QVERIFY(m_drives->prepares.isEmpty());
        // The marks are kept.
        QCOMPARE(listed(), u"new a"_s);
    }

    // As a Raspberry Pi's card: only marked before it is opened, its boot files found then.
    void image_a_marked_drive_is_not_prepared_before_it_is_opened() {
        on_image::make_file(fs::path(m_root.toStdString()) / "bootcode.bin", 1);
        m_drives->answers_mounts = false;
        m_drives->plug_in(m_root, u"system-boot"_s, DriveReason::active_partition, DriveState::warned);
        constexpr qint64 system_size = 3'500'000'000;
        m_drives->drives[0].marked_active = true;
        m_drives->drives[0].partitions = 2;
        m_drives->drives[0].other_parts = 1;
        m_drives->drives[0].others = {{.label = u"writable"_s, .file_system = u"ext4"_s, .size = system_size}};
        m_drives->announce();
        choose_drive(m_root);
        QCOMPARE(m_drives->mounts, QStringList{m_root});
        QVERIFY(m_drives->drives[0].mount_point.isEmpty());
        QVERIFY(!prepare_action()->isEnabled());
        QCOMPARE(message_buttons(), QStringList());
        // Forced on, the guard in prepare() is what stops it, not QAction running nothing on a disabled action.
        prepare_action()->setEnabled(true);
        prepare_action()->trigger();
        m_drives->answer_mount(m_root);
        QTRY_COMPARE(message_buttons(), QStringList{u"Prepare for player…"_s});
        QVERIFY(shows_part(u"bootcode.bin"_s));
        in_dialog([](const PrepareDialog& dialog) {
            QVERIFY(says(dialog, u"It starts a computer"_s));
            QVERIFY(says(dialog, u"“writable” (3"_s));
            QVERIFY(says(dialog, u"bootcode.bin"_s));
            QCOMPARE(erase(dialog)->text(), u"Erase everything"_s);
            QVERIFY(!erase(dialog)->isEnabled());
            type(dialog, u"typed"_s, u"SYSTEM"_s);
            QVERIFY(!erase(dialog)->isEnabled());
            button_in(dialog, u"Cancel"_s)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
        QTRY_VERIFY(button(u"Eject"_s)->isEnabled());
        QVERIFY(m_drives->prepares.isEmpty());
    }

    void image_boot_files_gone_are_forgotten() {
        plug_in_image({"a", "bootcode.bin"}, false);
        QTRY_COMPARE(message_buttons(), QStringList{u"Prepare for player…"_s});
        fs::remove(fs::path(m_root.toStdString()) / "bootcode.bin");
        press_read_again();
        QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
        in_dialog([](const PrepareDialog& dialog) {
            QVERIFY(!says(dialog, u"It starts a computer"_s));
            QVERIFY(erase(dialog)->isEnabled());
            button_in(dialog, u"Cancel"_s)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
        QTRY_VERIFY(!is_working());
    }

    void image_boot_files_that_came_while_it_was_asked_want_its_name() {
        plug_in_image({"a"});
        in_dialog([this](const PrepareDialog& dialog) {
            QVERIFY(erase(dialog)->isEnabled());
            on_image::make_file(fs::path(m_root.toStdString()) / "bootcode.bin", 1);
            in_dialog([](const PrepareDialog& again) {
                QVERIFY(says(again, u"It starts a computer"_s));
                QVERIFY(!erase(again)->isEnabled());
                button_in(again, u"Cancel"_s)->click();
            });
            erase(dialog)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
        QTRY_VERIFY(!is_working());
        QVERIFY(m_drives->prepares.isEmpty());
    }

    // The mark and the second part alone are enough.
    void a_marked_drive_that_does_not_open_wants_its_name() {
        m_drives->mount_error = DriveError::damaged;
        m_drives->plug_in(u"/nowhere"_s, u"system-boot"_s, DriveReason::active_partition, DriveState::warned);
        m_drives->drives[0].marked_active = true;
        choose_drive(u"/nowhere"_s);
        QTRY_COMPARE(message_buttons(), (QStringList{u"Read again"_s, u"Prepare for player…"_s}));
        in_dialog([](const PrepareDialog& dialog) {
            QVERIFY(says(dialog, u"It is marked as one that starts a computer"_s));
            QCOMPARE(erase(dialog)->text(), u"Erase everything"_s);
            QVERIFY(!erase(dialog)->isEnabled());
            type(dialog, u"typed"_s, u"system-boot"_s);
            QVERIFY(erase(dialog)->isEnabled());
            button_in(dialog, u"Cancel"_s)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_VERIFY(m_dialog_steps.isEmpty());
        QVERIFY(m_drives->prepares.isEmpty());
    }

    void image_a_drive_with_boot_files_is_prepared_after_its_name() {
        plug_in_image({"a"});
        fs::create_directories(fs::path(m_root.toStdString()) / "EFI" / "BOOT");
        on_image::make_file(fs::path(m_root.toStdString()) / "EFI" / "BOOT" / "BOOTX64.EFI", 1);
        press_read_again();
        QTRY_COMPARE(message_buttons(), QStringList{u"Prepare for player…"_s});
        in_dialog([](const PrepareDialog& dialog) {
            QVERIFY(says(dialog, u"It starts a computer"_s));
            QCOMPARE(erase(dialog)->text(), u"Erase 2 files"_s);
            QVERIFY(!erase(dialog)->isEnabled());
            type(dialog, u"typed"_s, u"MUSIC"_s);
            erase(dialog)->click();
        });
        press(u"Prepare for player…"_s);
        QTRY_COMPARE(m_drives->prepares.size(), 1);
    }

    void the_icon_has_a_drawing_of_every_size() {
        const QIcon icon = bundled_app_icon();
        for (const int size : bundled_icon_sizes) {
            // availableSizes proves the drawing: pixmap() would answer with the asked size whatever is bundled.
            QVERIFY(icon.availableSizes().contains(QSize(size, size)));
        }
    }

    // Every icon inked inside its margin at every size, and no two icons drawn alike.
    void every_action_icon_is_drawn_inside_its_margin() {
        for (const int size : action_icon_sizes) {
            std::vector<QImage> drawings;
            for (const ActionIcon icon : all_action_icons) {
                const QImage image = action_icon(icon).pixmap(QSize(size, size), 1).toImage();
                QCOMPARE(image.size(), QSize(size, size));
                const int margin = std::max(1, size / action_icon_margin_divisor);
                int inked = 0;
                for (int y = 0; y < size; ++y) {
                    for (int x = 0; x < size; ++x) {
                        if (qAlpha(image.pixel(x, y)) == 0) {
                            continue;
                        }
                        ++inked;
                        const bool inside = x >= margin && y >= margin && x < size - margin && y < size - margin;
                        QVERIFY2(inside, qPrintable(u"icon %1 at %2 px touches %3,%4"_s.arg(static_cast<int>(icon))
                                                        .arg(size).arg(x).arg(y)));
                    }
                }
                QVERIFY(inked > 0);
                QVERIFY(std::ranges::find(drawings, image) == drawings.end());
                drawings.push_back(image);
            }
        }
    }

    // Drawn in the device's pixels at a scale of 2, not scaled from another size: Qt's convention for the size handed to
    // an icon engine changed between versions, and Debian 13's Qt 6.8 runs this test too.
    void action_icons_are_drawn_at_the_screens_scale() {
        constexpr int logical = 22;
        constexpr qreal scale = 2.0;
        const QSize device = QSize(logical, logical) * scale;
        const QPixmap drawn = action_icon(ActionIcon::write).pixmap(QSize(logical, logical), scale);
        QCOMPARE(drawn.size(), device);
        QCOMPARE(drawn.devicePixelRatio(), scale);
        // The same pixels as drawn at that size.
        QImage pixels = drawn.toImage();
        pixels.setDevicePixelRatio(1.0);
        QCOMPARE(action_icon(ActionIcon::write).pixmap(device, 1.0).toImage(), pixels);
    }

    // The desktop's light or dark switch while the window shows: the toolbar's icons, drawn by us, take the new ink at once.
    void the_toolbar_icons_follow_a_palette_change_while_shown() {
        auto* write = qobject_cast<QToolButton*>(m_window->findChild<QToolBar*>()->widgetForAction(action(u"&Write"_s)));
        QVERIFY(write != nullptr);
        write->setEnabled(true);
        const auto light = QGuiApplication::palette();
        const auto restore_light = qScopeGuard([&light] { QGuiApplication::setPalette(light); });
        QVERIFY(!write->grab().isNull());
        const QColor light_ink = ink_on_corner_ground(write->grab().toImage());
        QVERIFY2(light_ink.lightnessF() < middle_lightness, qPrintable(light_ink.name()));
        QGuiApplication::setPalette(dark_palette_of(light));
        // No call but the palette's.
        QTRY_VERIFY2(ink_on_corner_ground(write->grab().toImage()).lightnessF() > middle_lightness,
                     qPrintable(ink_on_corner_ground(write->grab().toImage()).name()));
        QGuiApplication::setPalette(light);
        QTRY_VERIFY2(ink_on_corner_ground(write->grab().toImage()).lightnessF() < middle_lightness,
                     qPrintable(ink_on_corner_ground(write->grab().toImage()).name()));
    }

    // Every action that works on the list is on the toolbar, in one fixed row; the list has no right-click menu.
    void the_toolbar_holds_every_list_action() {
        auto* bar = m_window->findChild<QToolBar*>();
        const QList<QAction*> on_toolbar = bar->actions();
        for (const QString& text :
             {u"Re&name"_s, u"De&lete"_s, u"Move u&p"_s, u"Move &down"_s, u"Empty the &trash"_s, u"&Write"_s, u"&Eject"_s,
              u"Convert"_s}) {
            QVERIFY2(on_toolbar.contains(action(text)), qPrintable(text));
        }
        QCOMPARE(view()->contextMenuPolicy(), Qt::NoContextMenu);
    }

    // A toolbar too narrow for its buttons hides the last ones, Write among them.
    void the_window_keeps_the_whole_toolbar() {
        constexpr int narrow = 100;
        const QSize before = m_window->size();
        // The free space's slot has the width of its longest text, shown or not.
        m_window->resize(narrow, m_window->height());
        QTRY_VERIFY(m_window->width() > narrow);
        QVERIFY(m_window->width() >= m_window->findChild<QToolBar*>()->minimumWidth());
        // The toolbar's minimum follows its hint once the layout settles.
        QTRY_VERIFY(button(u"Write"_s)->isVisible());
        QTRY_VERIFY(button(u"Eject"_s)->isVisible());
        m_window->resize(before);
    }

    void details_need_a_chosen_drive() {
        // The toolbar keeps its buttons in place; one that cannot be used is greyed.
        QVERIFY(!info_action()->isEnabled());
        QVERIFY(!info_button()->isEnabled());
        plug_in_locked(DriveReason::mounted_read_only);
        QVERIFY(info_action()->isEnabled());
        QVERIFY(info_button()->isEnabled());
        m_drives->pull_out(from());
        QVERIFY(!info_action()->isEnabled());
    }

    void details_of_an_open_drive() {
        make_source(u"b.mp3"_s, "12345");
        make_source(u"a.MP3"_s, "123");
        make_source(u"cover.jpg"_s, "12");
        // A folder out of order under any way a file system lists it: its names are made neither up nor down.
        QVERIFY(QDir(from()).mkdir(u"trip"_s));
        for (const QString& name : {u"03"_s, u"10"_s, u"01"_s, u"07"_s, u"05"_s, u"09"_s, u"02"_s, u"08"_s, u"04"_s, u"06"_s}) {
            make_source(u"trip/%1.txt"_s.arg(name), "");
        }
        plug_in_locked(DriveReason::mounted_read_only);
        m_drives->drives[0].volume_id = u"5E1C-9A27"_s;
        m_drives->details_of[from()] = some_details();
        const QStringList before = tree_state(from());
        in_info([open_at = from()](InfoDialog& dialog) {
            QTRY_COMPARE(dialog.state(), ContentsState::read);
            const QString shown = dialog.findChild<QTextBrowser*>(u"text"_s)->toPlainText();
            QVERIFY(shown.contains(u"0123456789ABCDEF"_s));
            QVERIFY(shown.contains(u"leaves it out"_s));
            QVERIFY(shown.contains(u"Verbatim"_s));
            QVERIFY(shown.contains(u"USB, 480 Mbit/s (the device says USB 2.10)"_s));
            QVERIFY(shown.contains(u"FAT32 (vfat)"_s));
            // Read from the open folder: a file system of any cluster size.
            QVERIFY(shown.contains(u"Cluster size"_s));
            QVERIFY(!shown.contains(u"Not read"_s));
            const QString copied = dialog.text_to_copy();
            QVERIFY(copied.contains(u"Files: 13 files, 10 bytes"_s));
            QVERIFY(copied.contains(u".mp3: 2 files"_s));
            QVERIFY(copied.contains(u".jpg: 1 file"_s));
            // The order a folder on this computer holds its files in is its own; the counting is tested on made contents.
            QVERIFY(copied.contains(u"Folders in name order: "_s));
            QVERIFY(!copied.contains(u"0123456789ABCDEF"_s));
            QVERIFY(!copied.contains(u"Serial"_s));
            // What stays in can still tell the drive and its user, as the manual says.
            QVERIFY(copied.contains(u"Name: "_s));
            QVERIFY(copied.contains(u"Volume ID: 5E1C-9A27"_s));
            QVERIFY(copied.contains(u"Open at: "_s + open_at));
            QVERIFY(copied.contains(u"Not in order: /trip: "_s));
            QVERIFY(copied.contains(u"Locked"_s));
            dialog.findChild<QPushButton*>(u"copy"_s)->click();
            QCOMPARE(QGuiApplication::clipboard()->text(), copied);
            dialog.accept();
        });
        info_action()->trigger();
        // Nothing was opened, ejected, prepared or written.
        QVERIFY(m_drives->mounts.isEmpty());
        QVERIFY(m_drives->ejects.isEmpty());
        QVERIFY(m_drives->prepares.isEmpty());
        QCOMPARE(tree_state(from()), before);
    }

    void details_of_a_drive_that_is_not_open() {
        m_drives->plug_in(u"/nowhere"_s, {}, DriveReason::boot_partition, DriveState::locked);
        m_drives->details_of[u"/nowhere"_s] = some_details();
        choose_drive(u"/nowhere"_s);
        QVERIFY(info_action()->isEnabled());
        in_info([](InfoDialog& dialog) {
            QCOMPARE(dialog.state(), ContentsState::not_open);
            const QString copied = dialog.text_to_copy();
            QVERIFY(copied.contains(u"Files and folders: Not read: the drive is not open"_s));
            QVERIFY(copied.contains(u"Open at: Not open"_s));
            QVERIFY(copied.contains(u"Cluster size: Not read: the drive is not open"_s));
            QVERIFY(copied.contains(u"Reason: It starts a computer or installs a system on one."_s));
            dialog.accept();
        });
        info_action()->trigger();
        QVERIFY(m_drives->mounts.isEmpty());
    }

    void details_of_a_drive_the_library_did_not_describe() {
        plug_in_locked(DriveReason::mounted_read_only);
        in_info([](InfoDialog& dialog) {
            QTRY_COMPARE(dialog.state(), ContentsState::read);
            const QString copied = dialog.text_to_copy();
            QVERIFY(copied.contains(u"Partition table: Not known\n"_s));
            // What nobody described is not told as "no".
            QVERIFY(!copied.contains(u"Removable"_s));
            QVERIFY(copied.contains(u"Read-only: device: no\n"_s));
            dialog.accept();
        });
        info_action()->trigger();
    }

    void details_name_a_boot_file_as_the_reason_for_a_lock() {
        make_source(u"bootcode.bin"_s, "1");
        // Its partitions say nothing against it.
        m_drives->plug_in(from(), {});
        m_drives->drives[0].mount_point = from();
        choose_drive(from());
        QTRY_VERIFY(info_action()->isEnabled());
        in_info([](InfoDialog& dialog) {
            QTRY_COMPARE(dialog.state(), ContentsState::read);
            const QString copied = dialog.text_to_copy();
            QVERIFY(copied.contains(u"File that starts a computer: bootcode.bin"_s));
            QVERIFY(copied.contains(u"State: Locked"_s));
            QVERIFY(copied.contains(u"Reason: It starts a computer or installs a system on one."_s));
            dialog.accept();
        });
        info_action()->trigger();
    }

    void details_follow_the_drive_while_open() {
        plug_in_locked(DriveReason::mounted_read_only);
        m_drives->drives[0].free_space.reset();
        in_info([this](InfoDialog& dialog) {
            QTRY_COMPARE(dialog.state(), ContentsState::read);
            QVERIFY(dialog.text_to_copy().contains(u"Used and free: Not known yet"_s));
            QVERIFY(dialog.text_to_copy().contains(u"Cluster size: Not known yet"_s));
            constexpr qint64 free_bytes = 5'000'000'000;
            m_drives->drives[0].free_space = free_of(free_bytes);
            m_drives->announce();
            // Read again, now that the system is no more asked to count.
            QTRY_VERIFY(dialog.text_to_copy().contains(u"  Free: "_s));
            // The contents stay, the cluster size comes on its own.
            QCOMPARE(dialog.state(), ContentsState::read);
            QTRY_VERIFY(!dialog.text_to_copy().contains(u"Cluster size: Not known yet"_s));
            QVERIFY(dialog.text_to_copy().contains(u"Cluster size: "_s));
            QVERIFY(dialog.text_to_copy().contains(u"bytes)"_s));
            // A drive taken out closes the window.
            QTimer::singleShot(0, [this] { m_drives->pull_out(from()); });
            QTRY_VERIFY(!dialog.isVisible());
        });
        info_action()->trigger();
    }

    // A reading that hangs holds up neither the closing of the details nor the window behind them, and the eject waits
    // for it beside the window. What the reading says in the end reaches nothing.
    void details_closed_while_a_reading_hangs_hold_up_nothing_data() {
        QTest::addColumn<bool>("pulled_out");
        QTest::newRow("closed") << false;
        QTest::newRow("pulled out") << true;
    }

    void details_closed_while_a_reading_hangs_hold_up_nothing() {
        QFETCH(const bool, pulled_out);
        make_source(u"a"_s, "1");
        plug_in_locked(DriveReason::mounted_read_only);
        LstatGate gate;
        in_info([this, &gate, pulled_out](InfoDialog& dialog) {
            QTRY_VERIFY(gate.holds());
            QCOMPARE(dialog.state(), ContentsState::reading);
            if (pulled_out) {
                m_drives->pull_out(from());
            } else {
                dialog.reject();
            }
        });
        info_action()->trigger();
        // Held to the end of its wait, it would have ended had the window waited for it.
        QVERIFY(gate.holds());
        if (pulled_out) {
            QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
            QVERIFY(m_window->close());
            QVERIFY(gate.holds());
            return;
        }
        press(u"Eject"_s);
        QTest::qWait(short_wait_milliseconds);
        QVERIFY(gate.holds());
        QVERIFY(m_drives->ejects.isEmpty());
        gate.open();
        QTRY_COMPARE(m_drives->ejects, QStringList{from()});
    }

    // Opened again, the details begin to read once the reading left behind has ended, and show their own.
    void details_opened_again_read_after_the_reading_that_hangs() {
        make_source(u"a"_s, "1");
        plug_in_locked(DriveReason::mounted_read_only);
        LstatGate gate;
        in_info([&gate](InfoDialog& dialog) {
            QTRY_VERIFY(gate.holds());
            dialog.reject();
        });
        info_action()->trigger();
        QVERIFY(gate.holds());
        make_source(u"b"_s, "1");
        in_info([&gate](InfoDialog& dialog) {
            QTest::qWait(short_wait_milliseconds);
            QVERIFY(gate.holds());
            QCOMPARE(dialog.state(), ContentsState::reading);
            gate.open();
            QTRY_COMPARE(dialog.state(), ContentsState::read);
            QVERIFY(dialog.text_to_copy().contains(u"Files: 2 files, 2 bytes"_s));
            dialog.reject();
        });
        info_action()->trigger();
    }

    void details_do_not_call_a_drive_usable_that_was_not_read_whole() {
        InfoSubject subject;
        subject.drive.file_system = u"vfat"_s;
        subject.drive.state = DriveState::usable;
        subject.state = ContentsState::read;
        subject.facts.boot_file_unknown = true;
        const QString unknown = info_text(info_sections(subject));
        QVERIFY(unknown.contains(u"State: Not known: not all of its files could be read"_s));
        QVERIFY(!unknown.contains(u"State: Usable"_s));
        subject.facts.boot_file_unknown = false;
        subject.facts.report.unreadable_folders = 1;
        QVERIFY(info_text(info_sections(subject)).contains(u"State: Not known"_s));
        subject.facts.report.unreadable_folders = 0;
        QVERIFY(info_text(info_sections(subject)).contains(u"State: Usable"_s));
    }

    void details_name_a_folder_as_it_is_called() {
        InfoSubject subject;
        subject.state = ContentsState::read;
        constexpr int entries = 5;
        constexpr int out_of_place = 3;
        subject.facts.report.unordered = {{.path = u"/50%2 %L3"_s, .entries = entries, .out_of_place = out_of_place}};
        const QString text = info_text(info_sections(subject));
        QVERIFY2(text.contains(u"/50%2 %L3: 3 of 5 entries out of place"_s), qPrintable(text));
    }

    void details_of_a_folder_that_cannot_be_read() {
        m_drives->plug_in(u"/nowhere"_s, {}, DriveReason::mounted_read_only, DriveState::locked);
        m_drives->drives[0].mount_point = u"/nowhere/at/all"_s;
        choose_drive(u"/nowhere"_s);
        in_info([](InfoDialog& dialog) {
            QTRY_COMPARE(dialog.state(), ContentsState::unreadable);
            QVERIFY(dialog.text_to_copy().contains(u"Not read: it could not be read"_s));
            dialog.accept();
        });
        info_action()->trigger();
    }

    // ---- On a mounted image ----

    // Every change state shows its word, its own icon and its own muted colour: never the hue alone (WCAG 1.4.1).
    void image_marks_show_word_icon_and_colour_per_state() {
        plug_in_image({"a", "b", "c", "k", "r", "d/", "d/x"});
        // One entry per state: added, moved, renamed, moved and renamed, deleted, changed inside; "k" stays as it is.
        drop({make_source(u"new"_s, "1")}, 0);
        QTRY_VERIFY(entry(u"new"_s) != no_entry);
        QTRY_COMPARE(m_window->model().arrangement().mark(entry(u"new"_s)), Mark::added);
        const auto last_row = [this] {
            return static_cast<int>(m_window->model().arrangement().children(top_entry).size());
        };
        m_window->model().move({entry(u"b"_s)}, top_entry, last_row());
        QCOMPARE(m_window->model().arrangement().mark(entry(u"b"_s)), Mark::moved);
        QVERIFY(m_window->model().rename(entry(u"r"_s), u"rr"_s));
        QCOMPARE(m_window->model().arrangement().mark(entry(u"rr"_s)), Mark::renamed);
        QVERIFY(m_window->model().rename(entry(u"c"_s), u"cc"_s));
        m_window->model().move({entry(u"cc"_s)}, top_entry, last_row());
        QCOMPARE(m_window->model().arrangement().mark(entry(u"cc"_s)), Mark::moved_renamed);
        m_window->model().delete_entries({entry(u"a"_s)});
        QCOMPARE(m_window->model().arrangement().mark(entry(u"a"_s)), Mark::deleted);
        const Arrangement& list = m_window->model().arrangement();
        const int child = list.children(entry(u"d"_s)).front();
        m_window->model().delete_entries({child});
        QCOMPARE(m_window->model().arrangement().mark(child), Mark::deleted);
        QCOMPARE(m_window->model().arrangement().mark(entry(u"d"_s)), Mark::inside);
        QCOMPARE(m_window->model().arrangement().mark(entry(u"k"_s)), Mark::none);
        struct MarkedRow {
            Mark mark;
            QString name;
            QString word;
        };
        const std::array rows{MarkedRow{Mark::added, u"new"_s, u"New"_s},
                              MarkedRow{Mark::moved, u"b"_s, u"Moved"_s},
                              MarkedRow{Mark::renamed, u"rr"_s, u"Renamed"_s},
                              MarkedRow{Mark::moved_renamed, u"cc"_s, u"Moved and renamed"_s},
                              MarkedRow{Mark::deleted, u"a"_s, u"Deleted"_s},
                              MarkedRow{Mark::inside, u"d"_s, u"Changed inside"_s}};
        constexpr int icon_side = 22;
        std::array<QImage, rows.size()> drawings;
        std::array<QColor, rows.size()> colours;
        std::array<QColor, rows.size()> backgrounds;
        for (std::size_t at = 0; at < rows.size(); ++at) {
            const QModelIndex index = m_window->model().index_of(entry(rows[at].name), DriveModel::mark_column);
            QCOMPARE(m_window->model().arrangement().mark(entry(rows[at].name)), rows[at].mark);
            QCOMPARE(index.data().toString(), rows[at].word);
            const auto icon = index.data(Qt::DecorationRole).value<QIcon>();
            QVERIFY(!icon.isNull());
            drawings[at] = icon.pixmap(QSize(icon_side, icon_side)).toImage();
            QVERIFY(!drawings[at].isNull());
            colours[at] = index.data(Qt::ForegroundRole).value<QColor>();
            QVERIFY(colours[at].isValid());
            backgrounds[at] = index.data(Qt::BackgroundRole).value<QColor>();
            QVERIFY(backgrounds[at].isValid());
            for (std::size_t other = 0; other < at; ++other) {
                // No two states share a word, a drawing, a colour or a background tint.
                QVERIFY(rows[at].word != rows[other].word);
                QVERIFY(drawings[at] != drawings[other]);
                QVERIFY(colours[at] != colours[other]);
                QVERIFY(backgrounds[at] != backgrounds[other]);
            }
        }
        // No mark, no icon, no colour and no background.
        const QModelIndex plain = m_window->model().index_of(entry(u"k"_s), DriveModel::mark_column);
        QCOMPARE(plain.data().toString(), QString());
        QVERIFY(plain.data(Qt::DecorationRole).value<QIcon>().isNull());
        QVERIFY(!plain.data(Qt::ForegroundRole).isValid());
        QVERIFY(!plain.data(Qt::BackgroundRole).isValid());
        // The states' colours read on the list's grounds and on their own tint in the light and the dark scheme
        // alike (WCAG 1.4.3), and the tint itself stands off both row grounds (the mark differs from white and black
        // alike).
        constexpr double least_text_contrast = 4.5;
        constexpr double least_tint_contrast = 1.05;
        const auto reads_on = [&](const QPalette& palette) {
            for (const MarkedRow& row : rows) {
                const QModelIndex index = m_window->model().index_of(entry(row.name), DriveModel::mark_column);
                const auto colour = index.data(Qt::ForegroundRole).value<QColor>();
                const auto tint = index.data(Qt::BackgroundRole).value<QColor>();
                QVERIFY2(contrast_ratio(colour, palette.color(QPalette::Base)) >= least_text_contrast,
                         qPrintable(row.name + u": "_s + QString::number(contrast_ratio(colour, palette.color(QPalette::Base)))));
                QVERIFY2(contrast_ratio(colour, palette.color(QPalette::AlternateBase)) >= least_text_contrast,
                         qPrintable(row.name + u": "_s +
                                   QString::number(contrast_ratio(colour, palette.color(QPalette::AlternateBase)))));
                QVERIFY2(contrast_ratio(colour, tint) >= least_text_contrast,
                         qPrintable(row.name + u": "_s + QString::number(contrast_ratio(colour, tint))));
                QVERIFY2(contrast_ratio(tint, palette.color(QPalette::Base)) >= least_tint_contrast,
                         qPrintable(row.name + u": "_s + QString::number(contrast_ratio(tint, palette.color(QPalette::Base)))));
                QVERIFY2(contrast_ratio(tint, palette.color(QPalette::AlternateBase)) >= least_tint_contrast,
                         qPrintable(row.name + u": "_s +
                                   QString::number(contrast_ratio(tint, palette.color(QPalette::AlternateBase)))));
            }
        };
        const QPalette light = QGuiApplication::palette();
        reads_on(light);
        QPalette dark = light;
        constexpr int dark_ground = 0x23;
        constexpr int dark_alternate = 0x2d;
        constexpr int dark_text = 0xfa;
        dark.setColor(QPalette::Base, QColor(dark_ground, dark_ground, dark_ground + 3));
        dark.setColor(QPalette::AlternateBase, QColor(dark_alternate, dark_alternate, dark_alternate + 3));
        dark.setColor(QPalette::WindowText, QColor(dark_text, dark_text, dark_text));
        dark.setColor(QPalette::Text, QColor(dark_text, dark_text, dark_text));
        QGuiApplication::setPalette(dark);
        // Restored even when a contrast assertion fails mid-way, so no later test runs on the dark palette.
        const auto restore_light = qScopeGuard([&light] { QGuiApplication::setPalette(light); });
        reads_on(dark);
    }

    // The desktop's switch to dark while the list shows: a change mark's word and icon take the new ink at once.
    void image_marks_follow_a_palette_change_while_shown() {
        plug_in_image({"a"});
        drop({make_source(u"new"_s, "1")}, 0);
        QTRY_VERIFY(entry(u"new"_s) != no_entry);
        QTRY_COMPARE(m_window->model().arrangement().mark(entry(u"new"_s)), Mark::added);
        const QModelIndex index = m_window->model().index_of(entry(u"new"_s), DriveModel::mark_column);
        view()->clearSelection();
        const auto cell_ink = [&] {
            const QRect cell = view()->visualRect(index);
            const QImage picture = view()->viewport()->grab(cell).toImage();
            return ink_on_corner_ground(picture);
        };
        constexpr double least_mark_contrast = 4.5;
        const auto light = QGuiApplication::palette();
        const auto restore_light = qScopeGuard([&light] { QGuiApplication::setPalette(light); });
        const QColor light_ink = cell_ink();
        QVERIFY2(light_ink.lightnessF() < middle_lightness, qPrintable(light_ink.name()));
        QGuiApplication::setPalette(dark_palette_of(light));
        QTRY_VERIFY2(cell_ink().lightnessF() > middle_lightness, qPrintable(cell_ink().name()));
        QCOMPARE(index.data(Qt::ForegroundRole).value<QColor>(), mark_colour(Mark::added));
        QVERIFY(contrast_ratio(index.data(Qt::ForegroundRole).value<QColor>(), QGuiApplication::palette().color(QPalette::Base)) >= least_mark_contrast);
    }

    void image_writes_what_was_dropped() {
        plug_in_image({"b", "a"});
        const QString file = make_source(u"song?.mp3"_s, "abc");
        m_window->model().sort_entries(top_entry, SortKey::name);
        drop({file}, 1);
        QTRY_COMPARE(listed(), u"a song_.mp3 b"_s);
        QVERIFY(button(u"Write"_s)->isEnabled());
        // Nothing has changed on the drive yet.
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b a"_s);
        press(u"Write"_s);
        // Write alone does not eject: the drive stays mounted, with a notice.
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"MUSIC (32 GB) is written"_s), wait_milliseconds);
        QVERIFY(!shows(u"Safe to unplug"_s));
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a song_.mp3 b"_s);
        QCOMPARE(on_image::read_file((m_root + u"/song_.mp3"_s).toStdString()), "abc");
        QVERIFY(m_drives->ejects.isEmpty());
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
        QCOMPARE(m_drives->ejects, QStringList{m_root});
    }

    void image_an_ejected_card_opens_again_only_when_chosen() {
        m_drives->eject_removes = false;
        plug_in_image({"a"});
        press(u"Eject"_s);
        QTRY_VERIFY(shows(u"Safe to unplug"_s));
        m_drives->announce();
        QVERIFY(shows(u"Safe to unplug"_s));
        choose_drive(m_root);
        QTRY_COMPARE(listed(), u"a"_s);
    }

    void image_undo_takes_everything_back() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        drop({make_source(u"x"_s, "x")}, 0);
        QTRY_COMPARE(listed(), u"x a b"_s);
        m_window->model().undo_stack().undo();
        m_window->model().undo_stack().undo();
        QCOMPARE(listed(), u"b a"_s);
        QVERIFY(!button(u"Write"_s)->isEnabled());
    }

    void image_keeps_marks_when_another_program_changes_the_drive() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        on_image::make_file((m_root + u"/c"_s).toStdString(), 1);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"your marks were kept"_s), wait_milliseconds);
        QTRY_COMPARE(listed(), u"a b c"_s);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b a c"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a b c"_s);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    void image_names_the_new_files_whose_folder_is_gone() {
        plug_in_image({"a", "x/"});
        drop({make_source(u"new"_s, "1")}, 0);
        QTRY_COMPARE(listed(), u"new a x()"_s);
        m_window->model().move({entry(u"new"_s)}, entry(u"x"_s), 0);
        QCOMPARE(listed(), u"a x(new)"_s);
        QVERIFY(QDir(m_root).rmdir(u"x"_s));
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"so they were taken out of the list: new"_s), wait_milliseconds);
        QVERIFY(shows_part(u"your marks were kept"_s));
        QCOMPARE(listed(), u"a"_s);
    }

    // Two folders that would stand in each other, as the one that was to hold them is gone.
    void image_says_when_marks_cannot_be_kept() {
        plug_in_image({"X/", "A/", "A/B/"});
        const int inner = entry(u"B"_s);
        m_window->model().move({inner}, entry(u"X"_s), 0);
        m_window->model().move({entry(u"A"_s)}, inner, 0);
        QCOMPARE(listed(), u"X(B(A()))"_s);
        QVERIFY(QDir(m_root).rmdir(u"X"_s));
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"they could not be kept"_s), wait_milliseconds);
        QVERIFY(!shows_part(u"your marks were kept"_s));
        QCOMPARE(listed(), u"A(B())"_s);
        QVERIFY(!button(u"Write"_s)->isEnabled());
    }

    // The same when the write ended for a reason of its own: that is still told.
    void image_marks_that_cannot_be_kept_leave_the_reason_of_a_failed_write() {
        plug_in_image({"X/", "A/", "A/B/"});
        const QString song = make_source(u"song"_s, "abc");
        drop({song}, 0);
        QTRY_VERIFY(entry(u"song"_s) != no_entry);
        const int inner = entry(u"B"_s);
        m_window->model().move({inner}, entry(u"X"_s), 0);
        m_window->model().move({entry(u"A"_s)}, inner, 0);
        QVERIFY(QFile::remove(song));
        // Another program removes the folder between the failure and the reading after it.
        const ActionAtNotice remover(m_window.get(), u"could not be read"_s, [this] { QDir().rmdir(m_root + u"/X"_s); });
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"they could not be kept"_s), wait_milliseconds);
        QVERIFY(!QFile::exists(m_root + u"/X"_s));
        QVERIFY(shows_part(u"song could not be read"_s));
    }

    void image_a_busy_drive_is_not_safe_to_unplug() {
        m_drives->eject_error = DriveError::busy;
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QTRY_COMPARE(listed(), u"a b"_s);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"Another program still uses it"_s), wait_milliseconds);
        QVERIFY(!shows(u"Safe to unplug"_s));
        // Once the other program lets go, the eject goes through.
        m_drives->eject_error.reset();
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    // The seen state of the first write is stale by the second one; it must not refuse the second.
    // The image is read only once the write and its reading back have ended: read while it runs, it shows the entries
    // on their way through the work folders ("c a", then "c a b" and "a b c" again), and a name renamed between its
    // listing and its stat throws.
    void image_a_second_write_right_after_the_first() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a b"_s);
        drop({make_source(u"c"_s, "c")}, 0);
        QTRY_COMPARE(listed(), u"c a b"_s);
        QVERIFY(button(u"Write"_s)->isEnabled());
        press(u"Write"_s);
        QVERIFY(is_working());
        // Ended either way; a refusal against the stale seen state is told as a change.
        QTRY_VERIFY_WITH_TIMEOUT(!is_working(), wait_milliseconds);
        QVERIFY(!shows_part(u"Another program changed what is on it"_s));
        // The notice of a write read back, not the page of a reading back that failed.
        QVERIFY(shows_part(u"is written, in the order of your list. Eject it when you are ready"_s));
        QCOMPARE(on_image::listed(m_root.toStdString()), u"c a b"_s);
        QCOMPARE(listed(), u"c a b"_s);
        QVERIFY(m_drives->ejects.isEmpty());
    }

    // Pulled out while the list is read again after a write: everything marked was written, so no question
    // about unwritten marks and no "is written" notice about a drive that is gone.
    void image_a_drive_pulled_out_while_read_again_after_a_write_gets_no_written_notice() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        m_drives->on_refresh = [this] { m_drives->pull_out(m_root); };
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Plug in a USB stick or an SD card"_s), wait_milliseconds);
        // No question either: the watchdog fails the test on one.
        QVERIFY(!shows_part(u"is written"_s));
        QVERIFY(!shows_part(u"taken out before everything marked"_s));
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a b"_s);
        QVERIFY(m_drives->ejects.isEmpty());
    }

    // Pulled out while the write ran into a refusal: told as gone, not as changed or faulty.
    void image_a_drive_pulled_out_while_the_write_is_refused_is_told_as_gone() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        on_image::make_file((m_root + u"/c"_s).toStdString(), 1);
        QTimer::singleShot(0, [this] { m_drives->pull_out(m_root); });
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"stick or card is gone"_s), wait_milliseconds);
        QVERIFY(!shows_part(u"Another program changed what is on it"_s));
        QVERIFY(!shows_part(u"reported a fault"_s));
        QVERIFY(!shows_part(u"is written"_s));
        // Nothing was written: the drive is as it was, with the file that came to it.
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b a c"_s);
    }

    // A window closed while an eject runs closes once the drive is gone: nothing is left to eject.
    void image_a_window_closed_during_an_eject_closes_when_the_drive_is_gone() {
        plug_in_image({"a"});
        m_drives->eject_error = DriveError::gone;
        press(u"Eject"_s);
        QVERIFY(!m_window->close()); // busy: the close waits for the eject
        QTRY_VERIFY_WITH_TIMEOUT(!m_window->isVisible(), wait_milliseconds);
        QCOMPARE(m_drives->ejects, QStringList{m_root});
    }

    void image_warns_before_a_card_of_another_use_changes_data() {
        QTest::addColumn<QString>("folder");
        QTest::addColumn<bool>("marked");
        QTest::addColumn<QString>("warning");
        QTest::newRow("camera") << u"DCIM"_s << false << u"looks like a camera's card"_s;
        QTest::newRow("phone") << u"Android"_s << false << u"looks like a phone's card"_s;
        QTest::newRow("starts a computer") << u"Music"_s << true << u"marked as one that starts a computer"_s;
    }

    void image_warns_before_a_card_of_another_use_changes() {
        QFETCH(const QString, folder);
        QFETCH(const bool, marked);
        QFETCH(const QString, warning);
        const std::string name = folder.toStdString();
        plug_in_image({name + "/", name + "/b", name + "/a"});
        if (marked) {
            warn_of_the_drive();
        }
        QTRY_VERIFY(shows_part(warning));
        QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
        m_window->model().sort_entries(top_entry, SortKey::name);
        m_before_answer = [warning] {
            QVERIFY2(question_text().contains(warning), qPrintable(question_text()));
            QCOMPARE(question_details(), u"Write to it anyway?"_s);
        };
        answer(u"Cancel"_s);
        press(u"Write"_s);
        QVERIFY(m_answers.isEmpty());
        QVERIFY(!is_working());
        QCOMPARE(on_image::listed(m_root.toStdString()), folder + u"(b a)"_s);
        QVERIFY(m_drives->ejects.isEmpty());
        answer(u"Write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), folder + u"(a b)"_s);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    void image_asks_about_names_that_are_there() {
        plug_in_image({"a"});
        answer(u"Leave those out"_s);
        drop({make_source(u"A"_s, "1"), make_source(u"b"_s, "1")}, 0);
        QTRY_COMPARE(listed(), u"b a"_s);
        answer(u"Add them as well"_s);
        drop({make_source(u"A"_s, "1")}, 0);
        QTRY_COMPARE(listed(), u"A (2) b a"_s);
        answer(u"Cancel"_s);
        drop({make_source(u"A"_s, "1")}, 0);
        // Once the question is answered, what came of it is done.
        QTRY_VERIFY(m_answers.isEmpty());
        QCOMPARE(listed(), u"A (2) b a"_s);
    }

    void image_asks_before_marks_are_lost() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        answer_to(u"Eject without writing them?"_s, u"Cancel"_s);
        press(u"Eject"_s);
        QVERIFY(m_drives->ejects.isEmpty());
        answer_to(u"Close Tidystick without writing them?"_s, u"Cancel"_s);
        QVERIFY(!m_window->close());
        answer(u"Do not write them"_s);
        press(u"Eject"_s);
        QTRY_VERIFY(shows(u"Safe to unplug"_s));
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b a"_s);
        QVERIFY(m_window->close());
    }

    // The yes was to the stick that is gone: the one in its place is not ejected.
    void image_a_stick_swapped_behind_the_eject_question_is_not_ejected() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        const QString other = m_files.filePath(u"other"_s);
        fs::create_directory(other.toStdString());
        m_before_answer = [this, other] {
            // The message about the lost marks comes on top of the question.
            m_answers.prepend(u"OK"_s);
            retry_step(&WindowTest::give_answer, 0, retry_limit);
            m_drives->drives.clear();
            m_drives->plug_in(other, u"OTHER"_s);
        };
        answer(u"Do not write them"_s);
        press(u"Eject"_s);
        QVERIFY(m_answers.isEmpty());
        // A folder of this computer: opened, and told as no stick.
        QTRY_VERIFY(shows_part(u"not on a USB stick"_s));
        QCOMPARE(m_drives->ejects, QStringList());
    }

    void image_says_when_the_drive_is_pulled_out() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        QString told;
        m_before_answer = [&told] {
            if (const auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                told = box->text();
            }
        };
        answer(u"OK"_s);
        m_drives->pull_out(m_root);
        QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
        QTRY_VERIFY(m_answers.isEmpty());
        QCOMPARE(told, u"MUSIC (32 GB) was taken out before everything marked for it was written."_s);
    }

    void image_marks_wait_for_udisks_to_come_back() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        drop({make_source(u"c"_s, "c")}, 0);
        QTRY_COMPARE(listed(), u"c a b"_s);
        const ThemeWithoutIcons theme;
        const auto drives = stop_udisks();
        QVERIFY(shows(u"Waiting for MUSIC (32 GB)"_s));
        QVERIFY(shows_picture());
        QVERIFY(shows_part(u"your marks are kept"_s));
        QCOMPARE(message_buttons(), QStringList());
        QVERIFY(!button(u"Write"_s)->isEnabled());
        QVERIFY(!button(u"Eject"_s)->isEnabled());
        m_drives->announce();
        QVERIFY(shows(u"Waiting for MUSIC (32 GB)"_s));
        // Closing asks about the marks as ever.
        answer(u"Cancel"_s);
        QVERIFY(!m_window->close());
        QVERIFY(m_answers.isEmpty());
        on_image::make_file((m_root + u"/d"_s).toStdString(), 1);
        start_udisks(drives);
        QTRY_COMPARE(listed(), u"c a b d"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"c a b d"_s);
    }

    // The answer to an opening UDisks was asked for before it went away comes when it is back: it is asked again.
    void image_an_opening_cut_off_by_udisks_is_tried_again() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        m_drives->mounts.clear();
        m_drives->answers_mounts = false;
        start_udisks(stop_udisks());
        QCOMPARE(m_drives->mounts, QStringList{m_root});
        start_udisks(stop_udisks());
        QVERIFY(shows_part(u"Opening MUSIC"_s));
        emit m_drives->mount_failed(m_root, DriveError::no_service);
        QCOMPARE(m_drives->mounts, (QStringList{m_root, m_root}));
        QVERIFY(shows_part(u"Opening MUSIC"_s));
        // Once: with UDisks there all the time, a second failure is told.
        emit m_drives->mount_failed(m_root, DriveError::no_service);
        QVERIFY(shows(u"MUSIC (32 GB) could not be opened"_s));
        m_drives->answers_mounts = true;
        press(u"Read again"_s);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        QCOMPARE(listed(), u"a b"_s);
    }

    // The drives library gives a drive another id when it is not sure.
    void image_marks_go_when_udisks_comes_back_without_the_same_drive_data() {
        QTest::addColumn<bool>("another");
        QTest::newRow("another id") << true;
        QTest::newRow("nothing there") << false;
    }

    void image_marks_go_when_udisks_comes_back_without_the_same_drive() {
        QFETCH(const bool, another);
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        auto drives = stop_udisks();
        drives[0].id = u"/two"_s;
        m_drives->answers_mounts = false;
        QString told;
        m_before_answer = [&told] {
            if (const auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                told = box->text();
            }
        };
        answer(u"OK"_s);
        start_udisks(another ? drives : QList<Drive>());
        QTRY_VERIFY(m_answers.isEmpty());
        QVERIFY(told.contains(u"was started anew, and Tidystick could not make sure that MUSIC (32 GB) is still"_s));
        QVERIFY(told.contains(u"was not written"_s));
        QVERIFY(!told.contains(u"taken out"_s));
        QVERIFY(shows_part(another ? u"Opening MUSIC"_s : u"Plug in a USB stick"_s));
        // Nothing is left to be asked about.
        QVERIFY(m_window->close());
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b a"_s);
    }

    // The kernel counted a new medium in the drive's place, as some readers make it after a sleep: the list is read anew,
    // and the marks stay as long as the files are as they were.
    void image_marks_stay_when_the_same_medium_is_counted_anew() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        m_drives->mounts.clear();
        count_anew(false);
        QVERIFY(shows_part(u"Opening MUSIC"_s));
        QCOMPARE(m_drives->mounts, QStringList{m_root});
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        QCOMPARE(listed(), u"a b"_s);
        QVERIFY(!shows_part(u"not written"_s));
        // An opening that fails on the way does not lose them either, nor the doubt.
        m_drives->mount_error = DriveError::busy;
        count_anew(false);
        QTRY_VERIFY(shows(u"MUSIC (32 GB) could not be opened"_s));
        m_drives->mount_error.reset();
        press(u"Read again"_s);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        QCOMPARE(listed(), u"a b"_s);
    }

    // While it is opened anew its partition may be gone for a moment: only the answer to the opening decides.
    void image_marks_stay_while_a_medium_counted_anew_settles() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        m_drives->answers_mounts = false;
        count_anew(false);
        const Drive whole = m_drives->drives[0];
        Drive& drive = m_drives->drives[0];
        drive.volume_id = u"none"_s;
        drive.state = DriveState::locked;
        drive.reason = DriveReason::no_file_system;
        m_drives->announce();
        QVERIFY(shows_part(u"Opening MUSIC"_s));
        drive = whole;
        m_drives->announce();
        m_drives->answer_mount(m_root);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        QCOMPARE(listed(), u"a b"_s);
    }

    // Ejected by another program to be taken out: it is not mounted again by itself.
    void image_an_eject_elsewhere_stays_when_the_medium_is_counted_anew() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        m_drives->mounts.clear();
        m_drives->drives[0].mount_point.clear();
        count_anew(false);
        QVERIFY(shows(u"Ejected by another program"_s));
        count_anew(false);
        QVERIFY(shows(u"Ejected by another program"_s));
        QCOMPARE(m_drives->mounts, QStringList());
        // The doubt is not forgotten on the way.
        on_image::make_file((m_root + u"/c"_s).toStdString(), 1);
        press(u"Read again"_s);
        QTRY_COMPARE(listed(), u"b a c"_s);
        QVERIFY(shows_part(u"The marked changes were not written."_s));
    }

    void image_another_medium_is_not_told_what_came_of_the_one_before() {
        plug_in_image({"b", "a"});
        m_drives->eject_error = DriveError::busy;
        m_drives->answers_mounts = false;
        press(u"Eject"_s);
        QTRY_VERIFY(shows_part(u"Opening MUSIC"_s));
        m_drives->answers_mounts = true;
        count_anew(true);
        m_drives->answer_mount(m_root);
        QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
        QVERIFY(!shows_part(u"Another program still uses it"_s));
    }

    void image_a_write_during_which_the_medium_is_counted_anew_data() {
        QTest::addColumn<bool>("closes");
        QTest::newRow("told once it is opened again") << false;
        QTest::newRow("closes once it is ejected") << true;
    }

    void image_a_write_during_which_the_medium_is_counted_anew() {
        QFETCH(const bool, closes);
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        m_drives->mounts.clear();
        const ActionAtDisabling stopper(button(u"Stop"_s), [this, closes] {
            count_anew(false);
            if (closes) {
                QVERIFY(!m_window->close());
            }
        });
        press(u"Write"_s);
        QTRY_COMPARE_WITH_TIMEOUT(m_drives->mounts, QStringList{m_root}, wait_milliseconds);
        if (closes) {
            QTRY_VERIFY(!m_window->isVisible());
            QCOMPARE(m_drives->ejects, QStringList{m_root});
        } else {
            QTRY_VERIFY(shows_part(u"is written, in the order of your list. Eject it when you are ready."_s));
            QVERIFY(m_drives->ejects.isEmpty());
        }
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a b"_s);
    }

    void image_a_window_that_was_to_close_does_not_stay_for_a_drive_that_cannot_be_ejected_data() {
        QTest::addColumn<bool>("pulled_out");
        QTest::addColumn<bool>("another");
        QTest::addColumn<bool>("locked");
        QTest::addColumn<bool>("ejects");
        QTest::newRow("pulled out") << true << false << false << false;
        QTest::newRow("another medium") << false << true << false << false;
        QTest::newRow("locked by now") << false << false << true << true;
        QTest::newRow("UDisks away for a moment") << false << false << false << true;
    }

    // Closed during a write, while its medium is counted anew, so that the eject waits for the opening.
    void image_a_window_that_was_to_close_does_not_stay_for_a_drive_that_cannot_be_ejected() {
        QFETCH(const bool, pulled_out);
        QFETCH(const bool, another);
        QFETCH(const bool, locked);
        QFETCH(const bool, ejects);
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        m_drives->mounts.clear();
        m_drives->answers_mounts = false;
        const ActionAtDisabling stopper(button(u"Stop"_s), [this] {
            count_anew(false);
            QVERIFY(!m_window->close());
        });
        press(u"Write"_s);
        QTRY_COMPARE_WITH_TIMEOUT(m_drives->mounts, QStringList{m_root}, wait_milliseconds);
        QVERIFY(m_window->isVisible());
        if (pulled_out) {
            m_drives->pull_out(m_root);
        } else {
            Drive& drive = m_drives->drives[0];
            if (another) {
                drive.volume_id = u"5678-ABCD"_s;
            } else if (locked) {
                drive.state = DriveState::locked;
                drive.reason = DriveReason::mounted_read_only;
            } else {
                // Nothing tells yet that the drive is gone, and it is not ejected: the window waits.
                const auto drives = stop_udisks();
                QVERIFY(m_window->isVisible());
                QVERIFY(shows(u"Waiting for MUSIC (32 GB)"_s));
                start_udisks(drives);
            }
            m_drives->answer_mount(m_root);
        }
        QTRY_VERIFY(!m_window->isVisible());
        QCOMPARE(m_drives->ejects, ejects ? QStringList{m_root} : QStringList());
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a b"_s);
    }

    // UDisks goes away while the drive is opened anew: the doubt about its medium stays.
    void image_marks_go_when_udisks_was_away_while_other_files_were_opened() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        on_image::make_file((m_root + u"/c"_s).toStdString(), 1);
        m_drives->answers_mounts = false;
        count_anew(false);
        const auto drives = stop_udisks();
        QVERIFY(shows(u"Waiting for MUSIC (32 GB)"_s));
        start_udisks(drives);
        m_drives->answer_mount(m_root);
        QTRY_COMPARE(listed(), u"b a c"_s);
        QVERIFY(shows_part(u"The marked changes were not written."_s));
    }

    void image_marks_go_when_a_medium_counted_anew_holds_other_files() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        on_image::make_file((m_root + u"/c"_s).toStdString(), 1);
        count_anew(false);
        QTRY_COMPARE(listed(), u"b a c"_s);
        QVERIFY(!button(u"Write"_s)->isEnabled());
        QVERIFY(shows_part(u"The marked changes were not written."_s));
    }

    void image_marks_go_when_another_medium_has_the_same_id_data() {
        QTest::addColumn<bool>("while_away");
        QTest::newRow("UDisks there") << false;
        QTest::newRow("UDisks away for a moment") << true;
    }

    void image_marks_go_when_another_medium_has_the_same_id() {
        QFETCH(const bool, while_away);
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        QString told;
        m_before_answer = [&told] {
            if (const auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                told = box->text();
            }
        };
        answer(u"OK"_s);
        if (while_away) {
            auto drives = stop_udisks();
            drives[0].volume_id = u"5678-ABCD"_s;
            start_udisks(drives);
        } else {
            count_anew(true);
        }
        QTRY_VERIFY(m_answers.isEmpty());
        QCOMPARE(told, u"MUSIC (32 GB) was taken out before everything marked for it was written."_s);
        QTRY_COMPARE(listed(), u"b a"_s);
        QVERIFY(!button(u"Write"_s)->isEnabled());
    }

    void image_marks_are_told_as_dropped_when_the_drive_comes_back_locked() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        auto drives = stop_udisks();
        drives[0].state = DriveState::locked;
        drives[0].reason = DriveReason::mounted_read_only;
        start_udisks(drives);
        QTRY_VERIFY(shows(u"MUSIC (32 GB) is left as it is"_s));
        QVERIFY(shows_part(u"The marked changes were not written."_s));
    }

    // The write ends in a refusal while UDisks is away: the drive is not told as gone, and the marks wait.
    void image_a_write_refused_while_udisks_is_away_is_told_by_its_own_reason() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        on_image::make_file((m_root + u"/c"_s).toStdString(), 1);
        QList<Drive> drives;
        QTimer::singleShot(0, [this, &drives] { drives = stop_udisks(); });
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Waiting for MUSIC (32 GB)"_s), wait_milliseconds);
        start_udisks(drives);
        QTRY_COMPARE(listed(), u"a b c"_s);
        QVERIFY(shows_part(u"Another program changed what is on it"_s));
        QVERIFY(!shows_part(u"stick or card is gone"_s));
        QVERIFY(button(u"Write"_s)->isEnabled());
    }

    void image_a_drive_pulled_out_behind_a_question_gets_nothing() {
        plug_in_image({"a"});
        m_before_answer = [this] { m_drives->pull_out(m_root); };
        answer(u"Add them as well"_s);
        drop({make_source(u"A"_s, "1")}, 0);
        QTRY_VERIFY(m_answers.isEmpty());
        QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
    }

    void image_a_drive_pulled_out_after_the_write_loses_nothing() {
        m_drives->eject_error = DriveError::gone;
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"The stick or card was taken out"_s), wait_milliseconds);
        QTest::qWait(short_wait_milliseconds);
        QVERIFY(shows(u"Not ejected"_s));
        QVERIFY(QApplication::activeModalWidget() == nullptr);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a b"_s);
    }

    void image_a_warning_stays_with_its_drive() {
        m_drives->eject_error = DriveError::busy;
        plug_in_image({"a"});
        m_drives->plug_in(u"/two"_s, u"TWO"_s);
        m_drives->answers_mounts = false;
        press(u"Eject"_s);
        QTRY_VERIFY(shows_part(u"Opening MUSIC"_s));
        choose_drive(u"/two"_s);
        m_drives->answers_mounts = true;
        m_drives->mount_error = DriveError::damaged;
        m_drives->answer_mount(u"/two"_s);
        QTRY_VERIFY(shows_part(u"may be damaged"_s));
        QVERIFY(!shows_part(u"do not unplug it yet"_s));
    }

    void image_another_order_is_no_mark_after_an_eject_elsewhere() {
        plug_in_image({"b", "a"});
        eject_elsewhere();
        QVERIFY(shows(u"Ejected by another program"_s));
        QVERIFY(shows_part(u"It was not written to."_s));
        on_image::make_file((m_root + u"/c"_s).toStdString(), 1);
        fs::remove((m_root + u"/b"_s).toStdString());
        on_image::make_file((m_root + u"/b"_s).toStdString(), 1);
        const QString on_drive = on_image::listed(m_root.toStdString());
        press(u"Read again"_s);
        QTRY_COMPARE(listed(), on_drive);
        QVERIFY(!button(u"Write"_s)->isEnabled());
    }

    // Remounted to another folder in one change: the window follows the new place, reads the list from there, keeps the
    // marks and writes there. The old place, a link to the image, is gone.
    void image_a_drive_remounted_elsewhere_is_read_from_its_new_place() {
        const fs::path root = m_root.toStdString();
        const fs::path old_place = m_files.filePath(u"old-place"_s).toStdString();
        const fs::path new_place = m_files.filePath(u"new-place"_s).toStdString();
        // Left by an earlier run of the test in this process.
        fs::remove(old_place);
        fs::remove(new_place);
        fs::create_directory_symlink(root, old_place);
        on_image::make_file(root / "a", 1);
        m_drives->plug_in(QString::fromStdString(old_place.string()), u"MUSIC"_s);
        QTRY_COMPARE(listed(), u"a"_s);
        drop({make_source(u"new"_s, "1")}, 0);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        on_image::make_file(root / "later", 1);
        fs::rename(old_place, new_place);
        m_drives->drives[0].mount_point = QString::fromStdString(new_place.string());
        m_drives->announce();
        // The marks are kept, and no question is asked: the watchdog fails the test on one.
        QTRY_COMPARE(listed(), u"new a later"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(root), u"new a later"_s);
    }

    void image_closes_when_its_drive_goes_behind_the_question() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        m_before_answer = [this] {
            // Its own message comes on top of the question.
            m_answers.prepend(u"OK"_s);
            retry_step(&WindowTest::give_answer, 0, retry_limit);
            m_drives->pull_out(m_root);
        };
        answer(u"Do not write them"_s);
        const bool closed = m_window->close();
        QVERIFY(m_answers.isEmpty());
        QVERIFY(closed);
    }

    void image_a_folder_around_the_drive_is_not_copied_to_it() {
        plug_in_image({"a"});
        for (const auto& end : {u""_s, u"/"_s}) {
            drop({QString::fromStdString(fs::path(m_root.toStdString()).parent_path().string()) + end}, 0);
            QVERIFY(shows_part(u"cannot be copied to it"_s));
            QCOMPARE(listed(), u"a"_s);
        }
    }

    void image_one_that_starts_a_computer_is_locked() {
        const fs::path boot = fs::path(m_root.toStdString()) / "EFI/BOOT";
        fs::create_directories(boot);
        on_image::make_file(boot / "BOOTX64.EFI", 1);
        m_drives->plug_in(m_root, u"MUSIC"_s);
        QTRY_VERIFY(shows(u"MUSIC (32 GB) is left as it is"_s));
        QVERIFY(shows_part(u"The file EFI/BOOT/BOOTX64.EFI shows"_s));
        QVERIFY(button(u"Eject"_s)->isEnabled());
        for (const auto& name : {u"Write"_s, u"Add files…"_s, u"Sort everything"_s}) {
            QVERIFY(!button(name)->isEnabled());
        }
        QVERIFY(!action(u"By &name"_s)->isEnabled());
        // No way round it.
        press(u"Read again"_s);
        QTRY_VERIFY(shows_part(u"BOOTX64.EFI"_s));
        QVERIFY(m_window->model().arrangement().plan().empty());
    }

    // The message says to erase it by "Prepare for player", so that is offered; also when the damage shows at the
    // reading after a write.
    void image_a_damaged_drive_can_be_prepared() {
        const fs::path damaged = fs::path(m_root.toStdString()) / "d/x";
        const auto answer = [&damaged](const fs::path& path) { return path == damaged ? ENOENT : 0; };
        const auto real_answers = qScopeGuard([] { answer_to_lstat() = {}; });
        answer_to_lstat() = answer;
        plug_in_image({"a", "d/", "d/x"}, false);
        QTRY_VERIFY(shows_part(u"The name d/x on this stick or card is damaged"_s));
        QTRY_COMPARE(message_buttons(), (QStringList{u"Read again"_s, u"Prepare for player…"_s}));
        answer_to_lstat() = {};
        press(u"Read again"_s);
        QTRY_COMPARE(listed(), u"a d(x)"_s);
        const Arrangement& list = m_window->model().arrangement();
        m_window->model().move({list.children(top_entry)[1]}, top_entry, 0);
        answer_to_lstat() = answer;
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"The name d/x on this stick or card is damaged"_s), wait_milliseconds);
        QTRY_COMPARE(message_buttons(), (QStringList{u"Read again"_s, u"Prepare for player…"_s}));
    }

    void image_one_made_to_start_a_computer_meanwhile_is_locked() {
        plug_in_image({"b", "a", "boot/", "EFI/", "EFI/song"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        on_image::make_file((m_root + u"/bootmgr"_s).toStdString(), 1);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"MUSIC (32 GB) is left as it is"_s), wait_milliseconds);
        QVERIFY(shows_part(u"The file bootmgr shows"_s));
        QVERIFY(m_drives->ejects.isEmpty());
        // Nothing is marked any more, so nothing is asked.
        QVERIFY(m_window->close());
    }

    void image_says_why_a_boot_file_is_not_moved() {
        plug_in_image({"a", "d/", "d/boot/", "d/boot/grub/", "d/boot/grub/grub.cfg", "d/A"});
        const Arrangement& list = m_window->model().arrangement();
        m_window->model().move(list.children(list.children(top_entry)[1]), top_entry, 0);
        QVERIFY(shows_part(u"one that starts a computer: boot"_s));
        QVERIFY(shows_part(u"of the same name, or cannot hold the name: A"_s));
        QVERIFY(!button(u"Write"_s)->isEnabled());
    }

    void image_says_that_other_parts_stay() {
        on_image::make_file((m_root + u"/b"_s).toStdString(), 1);
        on_image::make_file((m_root + u"/a"_s).toStdString(), 1);
        m_drives->plug_in(m_root, u"MUSIC"_s);
        m_drives->drives[0].other_parts = 1;
        m_drives->announce();
        QTRY_VERIFY(shows_part(u"several parts"_s));
        // No reason to ask before writing.
        m_window->model().sort_entries(top_entry, SortKey::name);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    void image_a_hard_disk_with_marks_is_hidden_only_after_a_question() {
        on_image::make_file((m_root + u"/b"_s).toStdString(), 1);
        on_image::make_file((m_root + u"/a"_s).toStdString(), 1);
        m_drives->plug_in_disk(m_root, u"BACKUP"_s);
        show_disks()->trigger();
        choose_drive(m_root);
        QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
        m_window->model().sort_entries(top_entry, SortKey::name);
        // Signals meanwhile find it listed.
        m_before_answer = [this] {
            m_drives->announce();
            QCOMPARE(question_details(), u"Hide this hard disk without writing them?"_s);
        };
        answer(u"Cancel"_s);
        show_disks()->trigger();
        QVERIFY(m_answers.isEmpty());
        QVERIFY(show_disks()->isChecked());
        QCOMPARE(listed(), u"a b"_s);
        answer(u"Do not write them"_s);
        show_disks()->trigger();
        QVERIFY(m_answers.isEmpty());
        QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
        QVERIFY(m_window->close());
    }

    void image_keeps_marks_when_another_program_ejects() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        eject_elsewhere();
        QVERIFY(shows(u"Ejected by another program"_s));
        QVERIFY(shows_part(u"The marked changes were not written to it."_s));
        press(u"Read again"_s);
        QTRY_COMPARE(listed(), u"a b"_s);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
    }

    // Ejected elsewhere after a good write: the page says the write is on it, not that nothing was written.
    void image_an_eject_elsewhere_after_a_write_says_what_is_on_it() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a b"_s);
        eject_elsewhere();
        QVERIFY(shows(u"Ejected by another program"_s));
        QVERIFY(shows_part(u"What was written to it is on it"_s));
        QVERIFY(!shows_part(u"was not written"_s));
    }

    // Marks dropped at the eject's question, then the eject fails busy: the warning not to unplug stays, and is
    // not replaced by "the marked changes were not written"; the list is back as the drive is.
    void image_a_failed_eject_after_dropped_marks_keeps_the_busy_warning() {
        m_drives->eject_error = DriveError::busy;
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        answer(u"Do not write them"_s);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"Another program still uses it"_s), wait_milliseconds);
        QVERIFY(!shows_part(u"marked changes were not written"_s));
        QVERIFY(!shows(u"Safe to unplug"_s));
        QTRY_COMPARE(listed(), u"b a"_s);
        QVERIFY(!button(u"Write"_s)->isEnabled());
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b a"_s);
    }

    // After a rename the notice of it and the warnings about the drive show together, not one instead of the other.
    void image_a_notice_after_a_rename_keeps_the_warnings() {
        plug_in_image({"DCIM/", "DCIM/a"});
        QTRY_VERIFY(shows_part(u"camera's card"_s));
        in_rename([](RenameDriveDialog& dialog) {
            name_field(dialog)->setText(u"NEW"_s);
            rename_button(dialog)->click();
        });
        rename_drive_action()->trigger();
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"It is renamed"_s), wait_milliseconds);
        QVERIFY(shows_part(u"camera's card"_s));
        QCOMPARE(listed(), u"DCIM(a)"_s);
    }

    // The window goes with its list changed.
    void image_closes_with_changes() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        answer(u"Cancel"_s);
        QVERIFY(!m_window->close());
        QVERIFY(m_answers.isEmpty());
        QVERIFY(m_window->isVisible());
        answer(u"Do not write them"_s);
        QVERIFY(m_window->close());
    }

    void image_a_camera_s_folder_moved_away_still_asks() {
        plug_in_image({"DCIM/", "DCIM/b", "x/"});
        const auto top = m_window->model().arrangement().children(top_entry);
        m_window->model().move({top[0]}, top[1], 0);
        answer(u"Cancel"_s);
        press(u"Write"_s);
        QVERIFY(m_answers.isEmpty());
        QVERIFY(m_drives->ejects.isEmpty());
    }

    // Only while the drive is as it was may it be pulled out.
    void a_write_says_when_not_to_unplug() {
        for (int number = 0; number <= static_cast<int>(WritePhase::finishing); ++number) {
            const auto phase = static_cast<WritePhase>(number);
            const QString text = MainWindow::text_of({.phase = phase, .name = "a.mp3"});
            const bool changes_nothing = phase == WritePhase::checking || phase == WritePhase::converting;
            QVERIFY2(text.contains(u"Do not unplug it yet"_s) != changes_nothing, qPrintable(text));
            const bool names_a_file = phase == WritePhase::converting || phase == WritePhase::copying || phase == WritePhase::deleting;
            QCOMPARE(text.contains(u"a.mp3"_s), names_a_file);
        }
    }

    void image_finishes_an_interrupted_write() {
        plug_in_image({"b", "TIDYSTK1/", "TIDYSTK1/a"});
        QTRY_VERIFY(shows_part(u"was interrupted"_s));
        QCOMPARE(listed(), u"b a"_s);
        // The listing shows a work folder's files as if in place, before the write too.
        const fs::path root = m_root.toStdString();
        QVERIFY(fs::exists(root / "TIDYSTK1"));
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QVERIFY(!fs::exists(root / first_work_folder));
        QVERIFY(fs::exists(root / "a"));
        QCOMPARE(on_image::listed(root), u"b a"_s);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    // Files that a rescue folder holds are counted for the space text by their places in the list: none is left once the list is
    // emptied, after the write and with the stick ejected.
    void image_brings_rescued_files_back() {
        const fs::path root = m_root.toStdString();
        const fs::path song = m_files.filePath(u"from/song"_s).toStdString();
        constexpr std::size_t song_bytes = std::size_t{100} << 10U;
        std::ofstream(song, std::ios::binary) << std::string(song_bytes, 's');
        const RescueFolder folder(root / rescue_folders.front());
        QVERIFY(folder.make());
        fs::copy_file(song, folder.path() / "song");
        folder.mark_whole();
        plug_in_image({"b", "a"});
        QCOMPARE(listed(), u"b a song"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(root), u"b a song"_s);
        QCOMPARE(on_image::read_file(root / "song"), on_image::read_file(song));
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    void image_stops_and_goes_on() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        constexpr std::size_t large = std::size_t{20} << 20U;
        drop({make_source(u"1"_s, std::string(large, 'x')), make_source(u"2"_s, std::string(large, 'y'))}, 0);
        QTRY_COMPARE(listed(), u"1 2 a b"_s);
        auto* bar = m_window->findChild<QProgressBar*>(u"progress"_s);
        QVERIFY(bar != nullptr);
        connect(bar, &QProgressBar::valueChanged, this, [this](int value) {
            if (value > 0) {
                button(u"Stop"_s)->click();
            }
        });
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"Stopped. What was written"_s), wait_milliseconds);
        bar->disconnect(this);
        QVERIFY(!shows(u"Safe to unplug"_s));
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        QTRY_COMPARE(listed(), u"1 2 a b"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"1 2 a b"_s);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    // A window closed during a write that is then stopped stays open with the outcome, so the stop is seen.
    void image_a_window_closed_during_a_stopped_write_stays_open_with_the_outcome() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        constexpr std::size_t large = std::size_t{20} << 20U;
        drop({make_source(u"1"_s, std::string(large, 'x')), make_source(u"2"_s, std::string(large, 'y'))}, 0);
        QTRY_COMPARE(listed(), u"1 2 a b"_s);
        auto* bar = m_window->findChild<QProgressBar*>(u"progress"_s);
        QVERIFY(bar != nullptr);
        bool closed_while_busy = true;
        bool tried_close = false;
        connect(bar, &QProgressBar::valueChanged, this, [this, &closed_while_busy, &tried_close](int value) {
            if (value > 0 && !tried_close) {
                tried_close = true;
                answer(u"Stop"_s);
                closed_while_busy = m_window->close();
            }
        });
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"Stopped. What was written"_s), wait_milliseconds);
        bar->disconnect(this);
        QVERIFY(!closed_while_busy); // busy: the close waited for the write to stop
        QVERIFY(m_window->isVisible()); // a stopped write does not close the window
        QVERIFY(m_drives->ejects.isEmpty());
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        // The window closes normally afterwards, asking about the unwritten marks.
        answer(u"Do not write them"_s);
        QVERIFY(m_window->close());
        QVERIFY(m_answers.isEmpty());
    }

    // From the finishing on nothing can be stopped: no question, and the window closes after the eject.
    void image_a_window_closed_as_the_write_finishes_closes_after_it() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        bool closed_at_once = true;
        const ActionAtDisabling closer(button(u"Stop"_s), [this, &closed_at_once] { closed_at_once = m_window->close(); });
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(!m_window->isVisible(), wait_milliseconds);
        QVERIFY(!closed_at_once);
        QCOMPARE(m_drives->ejects, QStringList{m_root});
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a b"_s);
    }

    // The same with an audio file ffmpeg takes no part of: the window stays, or it would never be named.
    void image_a_window_closed_as_the_write_finishes_stays_to_name_what_was_left_out() {
        if (!mark_a_bad_song()) {
            return;
        }
        const ActionAtDisabling closer(button(u"Stop"_s), [this] { m_window->close(); });
        answer(u"Write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"so they were left out: bad.wav"_s), wait_milliseconds);
        QTRY_VERIFY(!is_working());
        QTest::qWait(short_wait_milliseconds);
        QVERIFY(m_window->isVisible());
        QVERIFY(shows_part(u"so they were left out: bad.wav"_s));
        QVERIFY(m_drives->ejects.isEmpty());
        // Closed now, it closes.
        QVERIFY(m_window->close());
    }

    // "Cancel" in the question: the write, held before its first change, goes on and the window stays.
    void image_cancel_at_the_stop_question_lets_the_write_go_on() {
        AudioTagsGate gate;
        plug_in_image_with_audio({"b", "a"}, {"song.flac"});
        QTRY_VERIFY(gate.holds());
        m_window->model().sort_entries(top_entry, SortKey::name);
        press(u"Write"_s);
        answer(u"Cancel"_s);
        QVERIFY(!m_window->close());
        QVERIFY(m_answers.isEmpty());
        gate.open();
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QVERIFY(m_window->isVisible());
        QVERIFY(m_drives->ejects.isEmpty());
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a b song.flac"_s);
    }

    // The write ends while the question is still open: "Stop" comes too late, and the window ends ejected.
    void image_a_write_that_ends_behind_the_stop_question_ejects_and_closes() {
        AudioTagsGate gate;
        plug_in_image_with_audio({"b", "a"}, {"song.flac"});
        QTRY_VERIFY(gate.holds());
        m_window->model().sort_entries(top_entry, SortKey::name);
        press(u"Write"_s);
        m_before_answer = [this, &gate] {
            gate.open();
            // The notice of a write read back; the question itself says "is written" too.
            QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"in the order of your list"_s), wait_milliseconds);
        };
        answer(u"Stop"_s);
        QVERIFY(!m_window->close());
        QTRY_VERIFY_WITH_TIMEOUT(!m_window->isVisible(), wait_milliseconds);
        QCOMPARE(m_drives->ejects, QStringList{m_root});
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a b song.flac"_s);
    }

    // Pulled out behind the question as well: there is nothing to eject, and the window closes.
    void image_a_drive_pulled_out_behind_the_stop_question_after_the_write_closes_the_window() {
        AudioTagsGate gate;
        plug_in_image_with_audio({"b", "a"}, {"song.flac"});
        QTRY_VERIFY(gate.holds());
        m_window->model().sort_entries(top_entry, SortKey::name);
        press(u"Write"_s);
        m_before_answer = [this, &gate] {
            gate.open();
            QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"in the order of your list"_s), wait_milliseconds);
            m_drives->pull_out(m_root);
        };
        answer(u"Stop"_s);
        m_window->close();
        QTRY_VERIFY_WITH_TIMEOUT(!m_window->isVisible(), wait_milliseconds);
        QVERIFY(m_drives->ejects.isEmpty());
    }

    // The same with a song left out: the window stays, or it would not be named; also while UDisks is away. With the
    // drive pulled out as well, a message names it and the window closes.
    void image_a_write_with_a_song_left_out_behind_the_stop_question_names_it_data() {
        QTest::addColumn<int>("then");
        QTest::newRow("drive there") << 0;
        QTest::newRow("UDisks away") << 1;
        QTest::newRow("pulled out") << 2;
    }

    void image_a_write_with_a_song_left_out_behind_the_stop_question_names_it() {
        QFETCH(const int, then);
        if (!can_convert()) {
            QSKIP("ffmpeg is not installed");
        }
        AudioTagsGate gate;
        plug_in_image_with_audio({"a"}, {"song.flac"});
        QTRY_VERIFY(gate.holds());
        drop({make_source(u"bad.wav"_s, "no song")}, 1);
        QTRY_VERIFY(entry(u"bad.wav"_s) != no_entry);
        choose({u"bad.wav"_s});
        action(u"To &MP3"_s)->trigger();
        answer(u"Write"_s);
        press(u"Write"_s);
        QTRY_VERIFY(m_answers.isEmpty());
        QString told;
        m_before_answer = [this, &gate, &told, then] {
            if (then == 1) {
                static_cast<void>(stop_udisks());
            }
            gate.open();
            QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"so they were left out: bad.wav"_s), wait_milliseconds);
            if (then == 2) {
                m_drives->pull_out(m_root);
                // For the message that comes after this question.
                m_before_answer = [&told] {
                    if (const auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                        told = box->text();
                    }
                };
                answer(u"OK"_s);
            }
        };
        answer(u"Stop"_s);
        QCOMPARE(m_window->close(), then == 2);
        QCOMPARE(m_window->isVisible(), then != 2);
        QCOMPARE(told.contains(u"so they were left out: bad.wav"_s), then == 2);
        QVERIFY(m_drives->ejects.isEmpty());
        QVERIFY(m_window->close());
    }

    // The only warning before a stick still in use is pulled out: a busy drive keeps a closing window open.
    void image_a_window_closed_during_an_eject_of_a_busy_drive_stays_open() {
        m_drives->eject_error = DriveError::busy;
        plug_in_image({"a"});
        press(u"Eject"_s);
        QVERIFY(!m_window->close());
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"do not unplug it yet"_s), wait_milliseconds);
        QVERIFY(m_window->isVisible());
        QVERIFY(m_window->close());
    }

    void image_stop_while_dropped_files_are_looked_at_adds_nothing() {
        plug_in_image({"a"});
        drop({make_source(u"new"_s, "1")}, 0);
        press(u"Stop"_s);
        QTRY_VERIFY(!is_working());
        QCOMPARE(listed(), u"a"_s);
        QVERIFY(!button(u"Write"_s)->isEnabled());
    }

    void image_a_drive_pulled_out_while_dropped_files_are_looked_at_says_they_were_not_written() {
        plug_in_image({"a"});
        drop({make_source(u"new"_s, "1")}, 0);
        QString told;
        m_before_answer = [&told] {
            if (const auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                told = box->text();
            }
        };
        answer(u"OK"_s);
        m_drives->pull_out(m_root);
        QTRY_VERIFY(m_answers.isEmpty());
        QVERIFY2(told.contains(u"was taken out before everything marked"_s), qPrintable(told));
        QVERIFY(shows(u"Plug in a USB stick or an SD card"_s));
    }

    void the_count_before_a_prepare_can_be_ended_data() {
        QTest::addColumn<int>("how");
        QTest::newRow("stop") << 0;
        QTest::newRow("close") << 1;
        QTest::newRow("pull out") << 2;
    }

    // Stopped, closed or pulled out while the drive is counted: no question opens (the watchdog would fail on it).
    void the_count_before_a_prepare_can_be_ended() {
        QFETCH(const int, how);
        plug_in_locked(DriveReason::mounted_read_only);
        press(u"Prepare for player…"_s);
        QVERIFY(is_working());
        if (how == 0) {
            press(u"Stop"_s);
        } else if (how == 1) {
            QVERIFY(m_window->close());
        } else {
            m_drives->pull_out(from());
        }
        QTest::qWait(short_wait_milliseconds);
        QVERIFY(m_drives->prepares.isEmpty());
        if (how != 1) {
            QVERIFY(!is_working());
        }
    }

    // The write is on the drive, and the reading of it after the write fails.
    void image_a_write_that_cannot_be_read_back_is_told() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        const auto real_answers = qScopeGuard([] { answer_to_lstat() = {}; });
        // Stop is greyed as the write finishes, and again as the reading back starts.
        const ActionAtDisabling failing(
            button(u"Stop"_s), [] { answer_to_lstat() = [](const fs::path&) { return EIO; }; }, 2);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"MUSIC (32 GB) could not be read again"_s), wait_milliseconds);
        QVERIFY(shows_part(u"MUSIC (32 GB) is written, in the order of your list."_s));
        // Its marks are written: a close asks nothing.
        QVERIFY(m_window->close());
    }

    // Marks made after a write are told as not written, beside what is on the drive.
    void image_an_eject_elsewhere_after_a_write_and_new_marks_tells_both() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        drop({make_source(u"new"_s, "1")}, 0);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        m_drives->drives[0].mount_point.clear();
        m_drives->announce();
        QVERIFY(shows_part(u"What was written to it is on it."_s));
        QVERIFY(shows_part(u"The marked changes were not written."_s));
    }

    // Move up and down, and the three sorts, from their actions: a chosen folder is sorted, not the top.
    void image_the_move_and_sort_commands_act_on_what_is_chosen() {
        const fs::path folder = fs::path(m_root.toStdString()) / "d";
        fs::create_directory(folder);
        // By name a b c, by date c a b, by track b c a; on the drive c b a.
        const std::array<std::pair<const char*, int>, 3> made{{{"c.mp3", 3}, {"b.mp3", 1}, {"a.mp3", 2}}};
        for (const auto& [name, hours_ago] : made) {
            on_image::make_file(folder / name, 1);
            fs::last_write_time(folder / name, fs::file_time_type::clock::now() - std::chrono::hours(hours_ago));
        }
        plug_in_image({"z", "y"});
        const QString at_first = u"d(c.mp3 b.mp3 a.mp3) z y"_s;
        QCOMPARE(listed(), at_first);
        const std::array<std::pair<QString, int>, 3> tracks{{{u"b.mp3"_s, 1}, {u"c.mp3"_s, 2}, {u"a.mp3"_s, 3}}};
        const Arrangement& list = m_window->model().arrangement();
        for (const auto& [name, track] : tracks) {
            QTRY_VERIFY(list.tags(entry(name)));
        }
        for (const auto& [name, track] : tracks) {
            m_window->model().set_tags(entry(name), AudioTags{.track = track});
        }

        choose({u"b.mp3"_s});
        action(u"Move u&p"_s)->trigger();
        QCOMPARE(listed(), u"d(b.mp3 c.mp3 a.mp3) z y"_s);
        action(u"Move &down"_s)->trigger();
        QCOMPARE(listed(), at_first);
        action(u"Move &down"_s)->trigger();
        QCOMPARE(listed(), u"d(c.mp3 a.mp3 b.mp3) z y"_s);
        m_window->model().undo_stack().undo();

        const std::array<std::pair<QString, QString>, 3> sorts{{{u"By &name"_s, u"d(a.mp3 b.mp3 c.mp3) z y"_s},
                                                                {u"By &date"_s, u"d(c.mp3 a.mp3 b.mp3) z y"_s},
                                                                {u"By track n&umber"_s, u"d(b.mp3 c.mp3 a.mp3) z y"_s}}};
        for (const auto& [command, order] : sorts) {
            m_window->model().undo_stack().setIndex(0);
            QCOMPARE(listed(), at_first);
            choose({u"d"_s});
            action(command)->trigger();
            QCOMPARE(listed(), order);
        }
    }

    void image_added_files_and_folders_go_where_the_menu_says_data() {
        QTest::addColumn<QString>("chosen");
        QTest::addColumn<bool>("deleted");
        QTest::addColumn<QString>("expected");
        const auto row = [](const char* name, const QString& chosen, bool deleted, const QString& expected) {
            QTest::newRow(name) << chosen << deleted << expected;
        };
        row("nothing chosen", {}, false, u"d(x) .Trash(t) m(y) e new"_s);
        row("a folder", u"d"_s, false, u"d(x new) .Trash(t) m(y) e"_s);
        row("a file in a folder", u"x"_s, false, u"d(x new) .Trash(t) m(y) e"_s);
        row("a file", u"e"_s, false, u"d(x) .Trash(t) m(y) e new"_s);
        row("the trash", u".Trash"_s, false, u"d(x) .Trash(t) new m(y) e"_s);
        row("a folder to be deleted", u"d"_s, true, u"d(x) .Trash(t) m(y) e new"_s);
        row("another drive's folder", u"m"_s, false, u"d(x) .Trash(t) m() new e"_s);
    }

    // "Add files..." and "Add folder...": into the chosen folder, else behind the chosen entry, else at the end;
    // nothing comes into a folder to be deleted, the trash or a folder another drive is mounted on.
    void image_added_files_and_folders_go_where_the_menu_says() {
        QFETCH(const QString, chosen);
        QFETCH(const bool, deleted);
        QFETCH(const QString, expected);
        const auto real_answers = qScopeGuard([] { other_device_to_lstat() = {}; });
        if (chosen == u"m"_s) {
            other_device_to_lstat() = [](const fs::path& path) { return path.filename() == "m"; };
        }
        for (const std::string_view path : {"d/x", ".Trash/t", "m/y", "e"}) {
            const fs::path full = fs::path(m_root.toStdString()) / path;
            fs::create_directories(full.parent_path());
            on_image::make_file(full, 1);
        }
        plug_in_image({}, false);
        QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
        if (!chosen.isEmpty()) {
            choose({chosen});
        }
        if (deleted) {
            action(u"De&lete"_s)->trigger();
        }
        const QString before = listed();
        pick(make_source(u"new"_s, "1"));
        action(u"Add &files…"_s)->trigger();
        QTRY_COMPARE(listed(), expected);
        m_window->model().undo_stack().undo();
        QCOMPARE(listed(), before);
        if (!chosen.isEmpty() && !deleted) {
            choose({chosen});
        }
        // A folder lands by the same rules.
        const QString added = from() + u"/new-folder"_s;
        QVERIFY(QDir().mkpath(added));
        pick(added);
        action(u"Add f&older…"_s)->trigger();
        QString with_folder = expected;
        with_folder.replace(u"new"_s, u"new-folder()"_s);
        QTRY_COMPARE(listed(), with_folder);
    }

    // With the drive pulled out there is no list to say it beside.
    void image_what_was_left_out_is_named_also_when_the_drive_is_gone() {
        if (!mark_a_bad_song()) {
            return;
        }
        answer(u"Write"_s);
        press(u"Write"_s);
        QVERIFY(m_answers.isEmpty());
        m_drives->on_refresh = [this] { m_drives->pull_out(m_root); };
        QString told;
        m_before_answer = [&told] {
            if (const auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                told = box->text();
            }
        };
        answer(u"OK"_s);
        QTRY_VERIFY_WITH_TIMEOUT(m_answers.isEmpty(), wait_milliseconds);
        QVERIFY2(told.contains(u"so they were left out: bad.wav"_s), qPrintable(told));
    }

    // The first file is whole on the drive when the second one fails, and the reading back fails too.
    void image_a_write_that_failed_half_way_is_not_told_as_left_as_it_is() {
        plug_in_image({"a"});
        drop_two_of_which_the_second_fails();
        const auto real_answers = qScopeGuard([] { answer_to_lstat() = {}; });
        const ActionAtNotice failure(m_window.get(), u"2 could not be read"_s,
                                     [] { answer_to_lstat() = [](const fs::path&) { return EIO; }; });
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"MUSIC (32 GB) was not written to the end"_s), wait_milliseconds);
        QVERIFY(shows_part(u"2 could not be read"_s));
        QVERIFY(QFile::exists(m_root + u"/1"_s));
        // Read again without success, it is still so.
        press(u"Read again"_s);
        QTRY_VERIFY(!shows_part(u"Opening MUSIC"_s));
        QVERIFY(shows(u"MUSIC (32 GB) was not written to the end"_s));
        QVERIFY(shows_part(u"2 could not be read"_s));
        answer(u"Do not write them"_s);
        QVERIFY(m_window->close());
    }

    // The kernel makes the drive read-only at the fault: the page of the locked drive says how the write ended.
    void image_a_drive_locked_after_a_failed_write_says_how_the_write_ended() {
        plug_in_image({"a"});
        drop_two_of_which_the_second_fails();
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(button(u"Write"_s)->isEnabled() && shows_part(u"2 could not be read"_s), wait_milliseconds);
        m_drives->drives[0].state = DriveState::locked;
        m_drives->drives[0].reason = DriveReason::mounted_read_only;
        m_drives->announce();
        QVERIFY(shows(u"MUSIC (32 GB) was not written to the end"_s));
        QVERIFY(shows_part(u"2 could not be read"_s));
        QVERIFY(shows_part(u"It can only be looked at now"_s));
        QVERIFY(shows_part(u"Not everything that was marked is written."_s));
    }

    // A second write refused before it began takes nothing of the first one back.
    void image_a_drive_locked_after_a_refused_second_write_says_how_the_first_ended() {
        plug_in_image({"a"});
        drop_two_of_which_the_second_fails();
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(button(u"Write"_s)->isEnabled() && shows_part(u"2 could not be read"_s), wait_milliseconds);
        on_image::make_file((m_root + u"/c"_s).toStdString(), 1);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(button(u"Write"_s)->isEnabled() && shows_part(u"Another program changed"_s), wait_milliseconds);
        m_drives->drives[0].state = DriveState::locked;
        m_drives->drives[0].reason = DriveReason::mounted_read_only;
        m_drives->announce();
        QVERIFY(shows(u"MUSIC (32 GB) was not written to the end"_s));
        QVERIFY(shows_part(u"2 could not be read"_s));
    }

    // Titles that take long to read hold up nothing in the window, and nothing reads the drive once the eject begins.
    void image_an_eject_waits_for_the_titles_beside_the_window() {
        AudioTagsGate gate;
        plug_in_image_with_audio({}, {"song.flac"});
        QTRY_VERIFY(gate.holds());
        press(u"Eject"_s);
        QVERIFY(gate.holds());
        QVERIFY(shows(u"Making it safe to unplug. Do not unplug it yet…"_s));
        QTest::qWait(short_wait_milliseconds);
        QVERIFY(gate.holds());
        QVERIFY(m_drives->ejects.isEmpty());
        gate.open();
        QTRY_VERIFY(shows(u"Safe to unplug"_s));
        QCOMPARE(m_drives->ejects, QStringList{m_root});
    }

    void image_a_write_waits_for_the_titles_beside_the_window() {
        AudioTagsGate gate;
        plug_in_image_with_audio({"b", "a"}, {"song.flac"});
        QTRY_VERIFY(gate.holds());
        m_window->model().sort_entries(top_entry, SortKey::name);
        const QString before = on_image::listed(m_root.toStdString());
        press(u"Write"_s);
        QVERIFY(gate.holds());
        QVERIFY(is_working());
        QTest::qWait(short_wait_milliseconds);
        QVERIFY(gate.holds());
        QCOMPARE(on_image::listed(m_root.toStdString()), before);
        gate.open();
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a b song.flac"_s);
    }

    void image_another_drive_opens_after_the_titles_beside_the_window() {
        AudioTagsGate gate;
        plug_in_image_with_audio({}, {"song.flac"});
        QTRY_VERIFY(gate.holds());
        m_drives->plug_in(u"/two"_s, u"TWO"_s);
        choose_drive(u"/two"_s);
        QVERIFY(gate.holds());
        QVERIFY(shows_part(u"Opening TWO"_s));
        QTest::qWait(short_wait_milliseconds);
        QVERIFY(gate.holds());
        QVERIFY(!m_drives->mounts.contains(u"/two"_s));
        gate.open();
        QTRY_VERIFY(m_drives->mounts.contains(u"/two"_s));
    }

    // The program goes on for a moment behind a closed window: nothing starts then.
    void image_a_closed_window_opens_no_drive_any_more() {
        AudioTagsGate gate;
        plug_in_image_with_audio({}, {"song.flac"});
        QTRY_VERIFY(gate.holds());
        m_drives->plug_in(u"/two"_s, u"TWO"_s);
        choose_drive(u"/two"_s);
        QVERIFY(shows_part(u"Opening TWO"_s));
        QVERIFY(m_window->close());
        gate.open();
        QTest::qWait(short_wait_milliseconds);
        QVERIFY(!m_drives->mounts.contains(u"/two"_s));
    }

    // Dropped files count as marked while they are still looked at.
    void image_a_window_closed_over_files_being_looked_at_asks() {
        plug_in_image({"a"});
        answer(u"Cancel"_s);
        drop({make_source(u"new"_s, "1")}, 0);
        QVERIFY(shows(u"Looking at the files…"_s));
        QVERIFY(!m_window->close());
        QVERIFY(m_answers.isEmpty());
        QTRY_COMPARE(listed(), u"new a"_s);
    }

    void image_files_looked_at_while_the_drive_is_remounted_are_added() {
        plug_in_image({"a"});
        on_image::make_file(fs::path(m_root.toStdString()) / "later", 1);
        drop({make_source(u"new"_s, "1")}, 0);
        remount_elsewhere();
        QTRY_COMPARE(listed(), u"new a later"_s);
        QVERIFY(button(u"Write"_s)->isEnabled());
    }

    // The question about names that are there stays open while the list is replaced: its places are the old list's.
    void image_files_not_added_as_the_list_changed_behind_the_question_are_told() {
        plug_in_image({"a"});
        on_image::make_file(fs::path(m_root.toStdString()) / "later", 1);
        m_before_answer = [this] {
            remount_elsewhere();
            QTRY_COMPARE(listed(), u"a later"_s);
        };
        answer(u"Add them as well"_s);
        drop({make_source(u"a"_s, "1")}, 0);
        QTRY_VERIFY(shows_part(u"so nothing was added"_s));
        QCOMPARE(listed(), u"a later"_s);
    }

    // The write goes through while UDisks is away: said while it is waited for, and beside the list once it is back.
    void image_a_write_that_ends_while_udisks_is_away_is_told() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        QList<Drive> drives;
        const ActionAtDisabling stopper(button(u"Stop"_s), [this, &drives] { drives = stop_udisks(); });
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Waiting for MUSIC (32 GB)"_s), wait_milliseconds);
        QVERIFY(shows_part(u"MUSIC (32 GB) is written, in the order of your list."_s));
        QVERIFY(!shows_part(u"your marks are kept"_s));
        m_drives->announce();
        QVERIFY(shows(u"Waiting for MUSIC (32 GB)"_s));
        start_udisks(drives);
        QTRY_VERIFY(shows_part(u"Eject it when you are ready."_s));
        QCOMPARE(listed(), u"a b"_s);
        QVERIFY(!button(u"Write"_s)->isEnabled());
        press(u"Eject"_s);
        QTRY_VERIFY(shows(u"Safe to unplug"_s));
        QVERIFY(shows_part(u"is written, in the order of your list."_s));
    }

    void image_takes_only_what_is_on_this_computer() {
        plug_in_image({"a"});
        m_window->model().dropMimeData(urls({QUrl(u"https://example.org/x"_s)}).get(), Qt::CopyAction, 0, 0, {});
        QVERIFY(shows_part(u"not on this computer"_s));
        m_window->model().dropMimeData(urls({QUrl::fromLocalFile(m_root + u"/a"_s)}).get(), Qt::CopyAction, 0, 0, {});
        QVERIFY(shows_part(u"are on this stick or card already"_s));
        QCOMPARE(listed(), u"a"_s);
    }

    // A program that proposes to move files would delete them before they are on the drive.
    void image_files_from_outside_are_copied() {
        plug_in_image({"a"});
        const auto data = urls({QUrl::fromLocalFile(make_source(u"x"_s, "x"))});
        auto* view = m_window->findChild<DriveView*>();
        // In front of the row's name, wherever the columns stand.
        constexpr int margin = 5;
        const int name_x = view->header()->sectionViewportPosition(DriveModel::name_column) + margin;
        QCOMPARE(drag_drop(QPointF(name_x, margin), data.get(), Qt::CopyAction | Qt::MoveAction), Qt::CopyAction);
        // Dropped on the row itself: in front of it.
        QTRY_COMPARE(listed(), u"x a"_s);
        // A move alone is refused: files from outside are copied, never moved off the computer.
        drag_drop(QPointF(name_x, margin), data.get(), Qt::MoveAction, false);
    }

    // Several urls at once, a folder among them, land where the drop was: in front of the row, behind the row, or into
    // the folder the drop was on.
    void image_dropped_urls_land_at_the_drop_place() {
        plug_in_image({"b", "a", "d/", "d/y"});
        fs::create_directories(fs::path(from().toStdString()) / "f");
        on_image::make_file(fs::path(from().toStdString()) / "f" / "inner", 1);
        const auto data = urls({QUrl::fromLocalFile(make_source(u"x"_s, "x")),
                                QUrl::fromLocalFile(make_source(u"z"_s, "z")),
                                QUrl::fromLocalFile(QString::fromStdString((fs::path(from().toStdString()) / "f").string()))});
        auto* view = m_window->findChild<DriveView*>();
        // A drop is delivered where a drag enter was accepted, so an enter goes before every drop. The drop is aimed
        // at the name column, wherever the columns stand.
        constexpr int margin = 5;
        const int name_x = view->header()->sectionViewportPosition(DriveModel::name_column) + margin;
        const auto drop_at = [&](int x, int y) {
            QCOMPARE(drag_drop(QPointF(x, y), data.get(), Qt::CopyAction | Qt::MoveAction), Qt::CopyAction);
        };
        const QRect first_row = view->visualRect(view->model()->index(0, DriveModel::name_column));
        // Above the first row: in front of it, the files in the order of the urls, the folder with what is in it.
        drop_at(name_x, first_row.top() + 1);
        QTRY_COMPARE(listed(), u"x z f(inner) b a d(y)"_s);
        m_window->model().undo_stack().undo();
        QTRY_COMPARE(listed(), u"b a d(y)"_s);
        // Below the first row, over the Change column (the first by default): behind it.
        const int change_x = view->header()->sectionViewportPosition(DriveModel::mark_column) + margin;
        drop_at(change_x, first_row.bottom());
        QTRY_COMPARE(listed(), u"b x z f(inner) a d(y)"_s);
        m_window->model().undo_stack().undo();
        QTRY_COMPARE(listed(), u"b a d(y)"_s);
        // On the folder "d": into it.
        const QRect folder_row = view->visualRect(view->model()->index(2, DriveModel::name_column));
        drop_at(name_x, folder_row.center().y());
        QTRY_COMPARE(listed(), u"b a d(y x z f(inner))"_s);
        m_window->model().undo_stack().undo();
        QTRY_COMPARE(listed(), u"b a d(y)"_s);
        // An internal move over the same drag path: the row's own mime data dropped behind "a".
        const QModelIndexList dragged{view->model()->index(0, DriveModel::name_column)};
        auto internal = std::unique_ptr<QMimeData>(view->model()->mimeData(dragged));
        const QRect second_row = view->visualRect(view->model()->index(1, DriveModel::name_column));
        QCOMPARE(drag_drop(QPointF(name_x, second_row.bottom()), internal.get(), Qt::CopyAction | Qt::MoveAction),
                 Qt::CopyAction);
        QTRY_COMPARE(listed(), u"a b d(y)"_s);
    }

    // An internal move dropped in front of the first row (row 0, no parent), and one dropped on the first file
    // itself: both land in front of it.
    void image_internal_move_to_the_front() {
        plug_in_image({"a", "b", "c"});
        QTRY_COMPARE(listed(), u"a b c"_s);
        const QModelIndexList dragged{view()->model()->index(2, DriveModel::name_column)};
        auto internal = std::unique_ptr<QMimeData>(view()->model()->mimeData(dragged));
        QVERIFY(view()->model()->dropMimeData(internal.get(), Qt::MoveAction, 0, 0, {}));
        QTRY_COMPARE(listed(), u"c a b"_s);
        m_window->model().undo_stack().undo();
        QTRY_COMPARE(listed(), u"a b c"_s);
        // Dropping on the first file (row -1, parent = the file) lands in front of it, not behind.
        const QModelIndexList dragged2{view()->model()->index(2, DriveModel::name_column)};
        auto internal2 = std::unique_ptr<QMimeData>(view()->model()->mimeData(dragged2));
        const QModelIndex first = view()->model()->index(0, DriveModel::name_column);
        QVERIFY(view()->model()->dropMimeData(internal2.get(), Qt::MoveAction, -1, 0, first));
        QTRY_COMPARE(listed(), u"c a b"_s);
    }

    // An internal drag in the view itself: dropped above the first row, and on the center of the first row, both
    // land in front of it.
    void image_internal_drag_to_the_front() {
        plug_in_image({"a", "b", "c"});
        QTRY_COMPARE(listed(), u"a b c"_s);
        auto* view = m_window->findChild<DriveView*>();
        constexpr int margin = 5;
        const int name_x = view->header()->sectionViewportPosition(DriveModel::name_column) + margin;
        const auto internal_drop_at = [&](int y) {
            const QModelIndexList dragged{view->model()->index(2, DriveModel::name_column)};
            auto internal = std::unique_ptr<QMimeData>(view->model()->mimeData(dragged));
            QCOMPARE(drag_drop(QPointF(name_x, y), internal.get(), Qt::CopyAction | Qt::MoveAction), Qt::CopyAction);
        };
        const QRect first_row = view->visualRect(view->model()->index(0, DriveModel::name_column));
        // Above the first row: in front of it.
        internal_drop_at(first_row.top() + 1);
        QTRY_COMPARE(listed(), u"c a b"_s);
        m_window->model().undo_stack().undo();
        QTRY_COMPARE(listed(), u"a b c"_s);
        // On the first row itself: also in front of it.
        internal_drop_at(first_row.center().y());
        QTRY_COMPARE(listed(), u"c a b"_s);
    }

    // A drag can start from any column: the whole row is chosen, and the mime data takes the name column of it.
    void image_drag_from_another_column() {
        plug_in_image({"a", "b", "c"});
        QTRY_COMPARE(listed(), u"a b c"_s);
        auto* view = m_window->findChild<DriveView*>();
        const QModelIndexList dragged{view->model()->index(2, DriveModel::mark_column)};
        auto internal = std::unique_ptr<QMimeData>(view->model()->mimeData(dragged));
        QVERIFY(view->model()->dropMimeData(internal.get(), Qt::MoveAction, 0, 0, {}));
        QTRY_COMPARE(listed(), u"c a b"_s);
    }

    void image_deletes_what_is_marked_after_one_question() {
        plug_in_image({"b", "a", "d/", "d/x", "d/y"});
        choose({u"d"_s, u"b"_s});
        QVERIFY(action(u"De&lete"_s)->isEnabled());
        QTest::keyClick(view(), Qt::Key_Delete);
        // Marked, in place, and nothing is written.
        QCOMPARE(listed(), u"b a d(x y)"_s);
        QVERIFY(m_window->model().arrangement().is_deleted(entry(u"y"_s)));
        QCOMPARE(m_window->model().index(0, DriveModel::mark_column).data().toString(), u"Deleted"_s);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b a d(x y)"_s);
        // What is deleted is no place to rename or drop.
        QVERIFY(!action(u"Re&name"_s)->isEnabled());
        QVERIFY(button(u"Write"_s)->isEnabled());
        answer(u"Cancel"_s);
        press(u"Write"_s);
        QVERIFY(m_answers.isEmpty());
        QVERIFY(m_drives->ejects.isEmpty());
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b a d(x y)"_s);
        // The question says what goes, and where to read it all.
        m_before_answer = [] {
            const auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (box == nullptr) {
                QTest::qFail("no question is open", __FILE__, __LINE__);
                return;
            }
            QVERIFY(box->text().contains(u"for good, without going to a trash: 3 files and 1 folder"_s));
            QCOMPARE(box->detailedText(), u"b\nd/"_s);
        };
        answer(u"Delete and write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a"_s);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    void image_takes_back_a_deletion() {
        plug_in_image({"b", "a"});
        choose({u"a"_s});
        QTest::keyClick(view(), Qt::Key_Delete);
        QVERIFY(button(u"Write"_s)->isEnabled());
        m_window->model().undo_stack().undo();
        QVERIFY(!button(u"Write"_s)->isEnabled());
        QVERIFY(!m_window->model().arrangement().has_deletions());
    }

    // The locked page says when it drops marks: they were not written.
    void image_a_drive_that_turns_locked_says_the_marks_were_not_written() {
        plug_in_image({"a"});
        choose({u"a"_s});
        QTest::keyClick(view(), Qt::Key_Delete);
        QVERIFY(button(u"Write"_s)->isEnabled());
        m_drives->drives[0].state = DriveState::locked;
        m_drives->drives[0].reason = DriveReason::mounted_read_only;
        m_drives->announce();
        QTRY_VERIFY(shows(u"MUSIC (32 GB) is left as it is"_s));
        QVERIFY(shows_part(u"The marked changes were not written."_s));
        QVERIFY(!button(u"Write"_s)->isEnabled());
    }

    // As the drives library lists a drive whose answer about its access is late: read-only until it comes.
    void image_a_drive_no_longer_read_only_is_opened() {
        on_image::make_file(fs::path(m_root.toStdString()) / "a", 1);
        m_drives->plug_in(m_root, u"MUSIC"_s, DriveReason::mounted_read_only, DriveState::locked);
        QTRY_VERIFY(shows(u"MUSIC (32 GB) is left as it is"_s));
        m_drives->drives[0].state = DriveState::usable;
        m_drives->drives[0].reason = DriveReason::none;
        m_drives->announce();
        QTRY_COMPARE(listed(), u"a"_s);
        QVERIFY(button(u"Add files…"_s)->isEnabled());
    }

    // A change of the chosen drive's state to one that is not locked opens it again and drops the marks: told, not asked.
    void image_a_drive_that_changes_state_says_the_marks_were_not_written() {
        plug_in_image({"a"});
        choose({u"a"_s});
        QTest::keyClick(view(), Qt::Key_Delete);
        QVERIFY(button(u"Write"_s)->isEnabled());
        m_drives->drives[0].state = DriveState::warned;
        m_drives->drives[0].reason = DriveReason::active_partition;
        m_drives->announce();
        QTRY_VERIFY(shows_part(u"The marked changes were not written."_s));
        // Not asked: the watchdog fails the test on a question.
        QVERIFY(!m_window->model().arrangement().has_deletions());
    }

    // A drop of both what is on the drive and a folder around it tells both.
    void image_a_drop_of_both_kinds_of_unusable_paths_tells_both() {
        plug_in_image({"a"});
        const QString around = QFileInfo(m_root).absolutePath();
        m_window->model().dropMimeData(
            urls({QUrl::fromLocalFile(m_root + u"/a"_s), QUrl::fromLocalFile(around)}).get(), Qt::CopyAction, 0, 0, {});
        QVERIFY(shows_part(u"are on this stick or card already"_s));
        QVERIFY(shows_part(u"cannot be copied to it"_s));
    }

    // A link to a folder inside a dropped folder is left out of the list, with its own notice.
    void image_a_link_to_a_folder_inside_a_dropped_folder_is_left_out() {
        plug_in_image({"a"});
        const QString pack = m_files.filePath(u"from/pack"_s);
        fs::create_directory(pack.toStdString());
        make_source(u"pack/inside"_s, "1");
        fs::create_symlink(m_files.filePath(u"from"_s).toStdString(), (pack + u"/to-from"_s).toStdString());
        drop({pack}, 0);
        QTRY_VERIFY(shows_part(u"links to a folder: to-from"_s));
        QTRY_COMPARE(listed(), u"pack(inside) a"_s);
        QVERIFY(button(u"Write"_s)->isEnabled());
    }

    // A link in a dropped folder that leads to a file of the drive is left out as that file itself is, or a write that
    // deletes the file would find nothing to copy.
    void image_a_link_to_a_file_of_the_drive_inside_a_dropped_folder_is_left_out() {
        plug_in_image({"a"});
        const QString pack = m_files.filePath(u"from/pack"_s);
        fs::create_directory(pack.toStdString());
        make_source(u"pack/inside"_s, "1");
        fs::create_symlink((m_root + u"/a"_s).toStdString(), (pack + u"/to-a"_s).toStdString());
        fs::create_symlink(m_files.filePath(u"from/pack/inside"_s).toStdString(), (pack + u"/to-inside"_s).toStdString());
        drop({pack}, 0);
        QTRY_COMPARE(listed(), u"pack(inside to-inside) a"_s);
        QVERIFY(shows_part(u"are on this stick or card already"_s));
        QVERIFY(!shows_part(u"could not be read"_s));
    }

    // Marks dropped to open another drive were the other drive's: that drive's locked page does not speak of them.
    void image_a_locked_drive_chosen_over_marks_does_not_speak_of_them() {
        plug_in_image({"a"});
        choose({u"a"_s});
        QTest::keyClick(view(), Qt::Key_Delete);
        QVERIFY(button(u"Write"_s)->isEnabled());
        const QString locked = u"/locked"_s;
        m_drives->plug_in(locked, u"OTHER"_s, DriveReason::write_protected, DriveState::locked);
        answer(u"Do not write them"_s);
        choose_drive(locked);
        QVERIFY(m_answers.isEmpty());
        QTRY_VERIFY(shows(u"OTHER (32 GB) is left as it is"_s));
        QVERIFY(!shows_part(u"The marked changes were not written."_s));
    }

    // The Undo and Redo tooltips name the step they would take; with none, their words and keys stay.
    void image_undo_and_redo_tooltips_name_the_step() {
        plug_in_image({"b", "a.mp3"});
        const QString undo_words = u"Undo (Ctrl+Z)"_s;
        // Redo's keys are the platform theme's (Ctrl+Shift+Z under KDE, Ctrl+Y elsewhere).
        const QString redo_keys = action(u"&Redo"_s)->shortcut().toString(QKeySequence::NativeText);
        QVERIFY(!redo_keys.isEmpty());
        const QString redo_words = u"Redo (%1)"_s.arg(redo_keys);
        QCOMPARE(action(u"&Undo"_s)->toolTip(), undo_words);
        QCOMPARE(action(u"&Redo"_s)->toolTip(), redo_words);
        action(u"Put &numbers before the names"_s)->trigger();
        QCOMPARE(action(u"&Undo"_s)->toolTip(), u"Undo: Number the names (Ctrl+Z)"_s);
        QCOMPARE(action(u"&Redo"_s)->toolTip(), redo_words);
        m_window->model().undo_stack().undo();
        QCOMPARE(action(u"&Undo"_s)->toolTip(), undo_words);
        QCOMPARE(action(u"&Redo"_s)->toolTip(), u"Redo: Number the names (%1)"_s.arg(redo_keys));
        m_window->model().undo_stack().redo();
        QCOMPARE(action(u"&Redo"_s)->toolTip(), redo_words);
    }

    void image_numbers_the_names_from_the_menu_and_writes_them() {
        plug_in_image({"b", "a.mp3", "99 Luftballons.mp3", "d/", "d/y"});
        // Off until asked for.
        QCOMPARE(listed(), u"b a.mp3 99 Luftballons.mp3 d(y)"_s);
        QVERIFY(!button(u"Write"_s)->isEnabled());
        action(u"Put &numbers before the names"_s)->trigger();
        QCOMPARE(listed(), u"01 b 02 a.mp3 03 99 Luftballons.mp3 04 d(01 y)"_s);
        QVERIFY(button(u"Write"_s)->isEnabled());
        // The same again changes nothing and says so.
        action(u"Put &numbers before the names"_s)->trigger();
        QVERIFY(shows(u"Nothing to number: the names have their numbers already, or there are none here."_s));
        // One step back takes them all back.
        m_window->model().undo_stack().undo();
        QCOMPARE(listed(), u"b a.mp3 99 Luftballons.mp3 d(y)"_s);
        m_window->model().undo_stack().redo();
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"01 b 02 a.mp3 03 99 Luftballons.mp3 04 d(01 y)"_s);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    // A name that would be too long with its number is left as it is, and said so.
    void image_numbering_leaves_a_name_too_long_for_its_number() {
        // A FAT name holds at most 255 characters: with the number it is over that.
        constexpr int fat_name_limit = 255;
        const QString long_name(fat_name_limit, u'A');
        plug_in_image({long_name.toStdString(), "b"});
        QCOMPARE(listed(), long_name + u" b"_s);
        action(u"Put &numbers before the names"_s)->trigger();
        QTRY_VERIFY(shows_part(u"Left as they are"_s));
        QVERIFY(shows_part(long_name));
        // The other entry still gets its number, the next one after the refused name.
        QCOMPARE(listed(), long_name + u" 02 b"_s);
        QVERIFY(button(u"Write"_s)->isEnabled());
    }

    void image_takes_numbers_off_a_drive_read_again() {
        plug_in_image({"01 b", "02 c"});
        QCOMPARE(listed(), u"01 b 02 c"_s);
        // Read again: the run of numbers is read from the names, so they are still ours. A file that came meanwhile, as a
        // reading that finds the drive as it was replaces no list.
        on_image::make_file(fs::path(m_root.toStdString()) / "later", 1);
        press_read_again();
        QTRY_COMPARE(listed(), u"01 b 02 c later"_s);
        action(u"Take the numbers &off"_s)->trigger();
        QCOMPARE(listed(), u"b c later"_s);
        QVERIFY(button(u"Write"_s)->isEnabled());
    }

    void image_takes_new_files_out_without_a_question() {
        plug_in_image({"a"});
        drop({make_source(u"x"_s, "x")}, 0);
        QTRY_COMPARE(listed(), u"x a"_s);
        choose({u"x"_s});
        QVERIFY(action(u"Take out of the &list"_s)->isEnabled());
        QTest::keyClick(view(), Qt::Key_Delete);
        QCOMPARE(listed(), u"a"_s);
        QVERIFY(!button(u"Write"_s)->isEnabled());
    }

    void image_renames_with_f2_and_checks_the_name_as_it_is_typed() {
        plug_in_image({"b", "a.mp3", "C"});
        choose({u"a.mp3"_s});
        QTest::keyClick(view(), Qt::Key_F2);
        auto* editor = view()->findChild<QLineEdit*>();
        QVERIFY(editor != nullptr);
        QCOMPARE(editor->text(), u"a.mp3"_s);
        // Without its ending: that is what is usually changed.
        QTRY_COMPARE(editor->selectedText(), u"a"_s);
        const auto typed = [editor](const QString& text) {
            editor->setText(text);
            return editor->hasAcceptableInput();
        };
        QVERIFY(!typed(u"x:y.mp3"_s));
        QVERIFY(editor->toolTip().contains(u"cannot hold any of these"_s));
        QVERIFY(!typed(u"B"_s));
        QVERIFY(editor->toolTip().contains(u"capital letters"_s));
        QVERIFY(!typed(u"c"_s));
        QVERIFY(!typed(QString()));
        QVERIFY(!typed(u"tidystk1"_s));
        // Enter takes no name that the drive cannot hold.
        typed(u"x:y"_s);
        QTest::keyClick(editor, Qt::Key_Return);
        QCOMPARE(listed(), u"b a.mp3 C"_s);
        QVERIFY(view()->findChild<QLineEdit*>() == editor);
        QVERIFY(typed(u"song.mp3"_s));
        QVERIFY(editor->toolTip().isEmpty());
        QTest::keyClick(editor, Qt::Key_Return);
        QTRY_COMPARE(listed(), u"b song.mp3 C"_s);
        QCOMPARE(m_window->model().index(1, DriveModel::mark_column).data().toString(), u"Renamed"_s);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b a.mp3 C"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b song.mp3 C"_s);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    void image_takes_the_name_being_typed_when_the_write_starts() {
        plug_in_image({"b", "a"});
        // A change to write, so Write can be pressed.
        m_window->model().sort_entries(top_entry, SortKey::name);
        choose({u"a"_s});
        QTest::keyClick(view(), Qt::Key_F2);
        auto* editor = view()->findChild<QLineEdit*>();
        editor->setText(u"a:b"_s);
        QVERIFY(!view()->finish_editing());
        QCOMPARE(view()->findChild<QLineEdit*>(), editor);
        // Elsewhere is no reason to lose it either.
        QFocusEvent away(QEvent::FocusOut, Qt::MouseFocusReason);
        QCoreApplication::sendEvent(editor, &away);
        QCOMPARE(view()->findChild<QLineEdit*>(), editor);
        QVERIFY(!view()->finish_editing());
        editor->setText(u"c"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QTRY_VERIFY(view()->findChild<QLineEdit*>() == nullptr);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"c b"_s);
    }

    void image_keeps_a_name_the_drive_cannot_hold_open_over_another_row() {
        plug_in_image({"b", "a"});
        choose({u"a"_s});
        QTest::keyClick(view(), Qt::Key_F2);
        auto* editor = view()->findChild<QLineEdit*>();
        editor->setText(u"a:b"_s);
        QTest::mouseClick(view()->viewport(), Qt::LeftButton, Qt::NoModifier,
                          view()->visualRect(m_window->model().index_of(entry(u"b"_s))).center());
        QCOMPARE(view()->findChild<QLineEdit*>(), editor);
        QVERIFY(!view()->finish_editing());
    }

    void image_a_bad_name_typed_is_said_at_the_editor_on_write_and_numbers() {
        plug_in_image({"b", "a", "c"});
        // A change to write, so Write can be pressed.
        m_window->model().delete_entries({entry(u"c"_s)});
        QVERIFY(button(u"Write"_s)->isEnabled());
        choose({u"a"_s});
        QTest::keyClick(view(), Qt::Key_F2);
        auto* editor = view()->findChild<QLineEdit*>();
        editor->setText(u"a:b"_s);
        QVERIFY(!editor->hasAcceptableInput());
        // Write does nothing with the name, and says why at the editor, which takes the focus.
        press(u"Write"_s);
        QCOMPARE(view()->findChild<QLineEdit*>(), editor);
        QVERIFY(editor->toolTip().contains(u"cannot hold any of these"_s));
        QVERIFY(editor->hasFocus());
        QVERIFY(!is_working());
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b a c"_s);
        // Numbers, the same: nothing is numbered.
        action(u"Put &numbers before the names"_s)->trigger();
        QCOMPARE(view()->findChild<QLineEdit*>(), editor);
        QVERIFY(editor->hasFocus());
        QCOMPARE(listed(), u"b a c"_s);
    }

    void image_takes_a_name_typed_when_another_column_is_current() {
        plug_in_image({"b", "a"});
        choose({u"a"_s});
        view()->setCurrentIndex(m_window->model().index(view()->currentIndex().row(), DriveModel::mark_column));
        QTest::keyClick(view(), Qt::Key_F2);
        view()->findChild<QLineEdit*>()->setText(u"c"_s);
        QVERIFY(view()->finish_editing());
        QCOMPARE(m_window->model().arrangement().name(entry(u"c"_s)), u"c"_s);
    }

    void image_closes_with_a_name_half_typed() {
        plug_in_image({"b", "a"});
        choose({u"a"_s});
        QTest::keyClick(view(), Qt::Key_F2);
        view()->findChild<QLineEdit*>()->setText(u"half"_s);
        // The name the drive can hold counts as a mark: the question comes, and Cancel keeps the window open.
        answer(u"Cancel"_s);
        QVERIFY(!m_window->close());
        QVERIFY(m_answers.isEmpty());
        answer(u"Do not write them"_s);
        QVERIFY(m_window->close());
    }

    void image_renames_only_one_at_a_time_and_from_the_menu() {
        plug_in_image({"b", "a"});
        QVERIFY(!action(u"Re&name"_s)->isEnabled());
        choose({u"a"_s, u"b"_s});
        QVERIFY(!action(u"Re&name"_s)->isEnabled());
        choose({u"a"_s});
        QVERIFY(action(u"Re&name"_s)->isEnabled());
        action(u"Re&name"_s)->trigger();
        QVERIFY(view()->findChild<QLineEdit*>() != nullptr);
        QTest::keyClick(view()->findChild<QLineEdit*>(), Qt::Key_Escape);
        QCOMPARE(listed(), u"b a"_s);
        // No stray key or click starts it.
        QTest::keyClick(view(), Qt::Key_X);
        QTRY_VERIFY(view()->findChild<QLineEdit*>() == nullptr);
    }

    void image_empties_the_trash_of_the_drive() {
        // The trash of a user number nobody here has: the desktop completes this user's own trash on a drive (adds `files`
        // and `info`), also amid the write and again after the emptying, which then rightly tells of another program.
        const QString trash = u".Trash-4242"_s;
        const std::string in_trash = trash.toStdString() + "/";
        plug_in_image({"a", in_trash, in_trash + "t", in_trash + "u/", in_trash + "u/v", "b"});
        QTRY_VERIFY(shows_part(u"still take up"_s));
        QVERIFY(action(u"Empty the &trash"_s)->isEnabled());
        QVERIFY(!button(u"Write"_s)->isEnabled());
        action(u"Empty the &trash"_s)->trigger();
        QVERIFY(!action(u"Empty the &trash"_s)->isEnabled());
        QVERIFY(!shows_part(u"still take up"_s));
        QCOMPARE(m_window->model().index_of(entry(trash), DriveModel::mark_column).data().toString(),
                 u"Emptied"_s);
        answer(u"Delete and write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a %1() b"_s.arg(trash));
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    void image_replaces_a_file_by_one_dropped_with_its_name() {
        plug_in_image({"a", "song", "b"});
        choose({u"song"_s});
        QTest::keyClick(view(), Qt::Key_Delete);
        // Its name is free: nothing is asked about the same name.
        drop({make_source(u"song"_s, "new")}, 1);
        QTRY_COMPARE(files_to_copy(m_window->model().arrangement()), 1);
        // The old one stays in sight, struck out, until the write.
        QCOMPARE(listed(), u"a song song b"_s);
        answer(u"Delete and write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::read_file((m_root + u"/song"_s).toStdString()), "new");
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a song b"_s);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    void image_keeps_deletions_and_names_when_another_program_changes_the_drive() {
        plug_in_image({"b", "a", "d"});
        choose({u"a"_s});
        QTest::keyClick(view(), Qt::Key_Delete);
        QVERIFY(m_window->model().rename(entry(u"d"_s), u"e"_s));
        on_image::make_file((m_root + u"/c"_s).toStdString(), 1);
        answer(u"Delete and write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"your marks were kept"_s), wait_milliseconds);
        QTRY_COMPARE(listed(), u"b a e c"_s);
        QVERIFY(m_window->model().arrangement().is_deleted(entry(u"a"_s)));
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b a d c"_s);
        answer(u"Delete and write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b e c"_s);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    // ---- Conversions ----

    void the_conversion_settings_are_kept() {
        // Values of the menus other than the defaults.
        constexpr int mp3_quality = 2;
        constexpr int flac_compression = 5;
        constexpr int flac_bits = 16;
        constexpr int aac_rate = 48'000;
        constexpr int vorbis_quality = 9;
        ConversionSettings wanted;
        wanted.of(AudioFormat::mp3).variable = true;
        wanted.of(AudioFormat::mp3).quality = mp3_quality;
        wanted.of(AudioFormat::flac).compression = flac_compression;
        wanted.of(AudioFormat::flac).bits = flac_bits;
        wanted.of(AudioFormat::aac).sample_rate = aac_rate;
        wanted.of(AudioFormat::ogg_vorbis).quality = vorbis_quality;
        // The dialog shows what it is given and gives back what it shows.
        const ConversionDialog dialog(wanted);
        QVERIFY(dialog.findChild<QTabWidget*>(u"formats"_s) != nullptr);
        QCOMPARE(dialog.findChild<QTabWidget*>(u"formats"_s)->count(), static_cast<int>(conversion_targets.size()));
        const ConversionSettings shown = dialog.settings();
        QCOMPARE(shown.formats, wanted.formats);
        const auto guard = clear_settings({u"conversion/mp3"_s, u"conversion/flac"_s, u"conversion/aac"_s,
                                           u"conversion/vorbis"_s});
        QCOMPARE(read_conversion_settings().formats, ConversionSettings().formats);
        save_conversion_settings(wanted);
        QCOMPARE(read_conversion_settings().formats, wanted.formats);
        // A value spoilt by hand falls back to the default.
        QSettings().setValue(u"conversion/flac"_s, u"compression=99 bits=17"_s);
        QCOMPARE(read_conversion_settings().of(AudioFormat::flac), default_settings(AudioFormat::flac));
    }

    // Cancel changes nothing; Use keeps the settings, and the size in the list and the space left follow them. What
    // another window saves in the settings file meanwhile changes neither of the two until the dialog shows it, and the
    // write converts by what is shown.
    void image_the_conversion_settings_chosen_in_the_menu_are_kept_and_used() {
        if (!can_convert()) {
            QSKIP("ffmpeg is not installed");
        }
        const auto restore = clear_settings({u"conversion/mp3"_s, u"conversion/aac"_s, u"conversion/vorbis"_s,
                                             u"conversion/flac"_s, u"conversion/wav"_s, u"conversion/alac"_s});
        m_window->model().set_conversion_settings(read_conversion_settings());
        plug_in_image_with_audio({"a"}, {"song.flac"});
        // So little that the size of one song shows in the text.
        constexpr qint64 small_free_space = 1'000'000;
        m_drives->drives[0].free_space = free_of(small_free_space);
        m_drives->announce();
        // The size is estimated by the length, which is read beside the window.
        QTRY_VERIFY(!m_window->model().index_of(entry(u"song.flac"_s), DriveModel::length_column).data().toString().isEmpty());
        choose({u"song.flac"_s});
        action(u"To &MP3"_s)->trigger();
        const auto size = [this] {
            return m_window->model().index_of(entry(u"song.mp3"_s), DriveModel::size_column).data().toString();
        };
        // The dialog opened from the menu, with `step` in it, which ends it.
        const auto in_settings = [this](const std::function<void(ConversionDialog&)>& step) {
            bool ran = false;
            QTimer timer;
            timer.setSingleShot(true);
            connect(&timer, &QTimer::timeout, this, [this, &step, &ran] {
                auto* open = qobject_cast<ConversionDialog*>(QApplication::activeModalWidget());
                QVERIFY2(open != nullptr, "the conversion settings are not open");
                run_step([&step](ConversionDialog& dialog) { step(dialog); }, *open);
                ran = true;
            });
            timer.start(0);
            action(u"Conversion &settings…"_s)->trigger();
            QVERIFY(ran);
        };
        // The first choice of every menu of the dialog, then Use or Cancel.
        const auto choose_first = [&in_settings](bool accept) {
            bool chosen = false;
            in_settings([accept, &chosen](ConversionDialog& dialog) {
                const auto shown = dialog.settings().formats;
                for (QComboBox* box : dialog.findChildren<QComboBox*>()) {
                    box->setCurrentIndex(0);
                }
                chosen = dialog.settings().formats != shown;
                button_in(dialog, accept ? u"Use"_s : u"Cancel"_s)->click();
            });
            QVERIFY(chosen);
        };
        const auto formats = read_conversion_settings().formats;
        const QString size_before = size();
        const QString space_before = space_text();
        choose_first(false);
        QCOMPARE(read_conversion_settings().formats, formats);
        QCOMPARE(size(), size_before);
        QCOMPARE(space_text(), space_before);
        choose_first(true);
        QVERIFY(read_conversion_settings().formats != formats);
        QVERIFY2(size() != size_before, qPrintable(size_before));
        QVERIFY2(space_text() != space_before, qPrintable(space_before));

        // Another window of the program saves a higher bit rate than the one chosen here.
        const int chosen_kilobits = read_conversion_settings().of(AudioFormat::mp3).kilobits;
        const int other_kilobits = offered_kilobits.back();
        QVERIFY(chosen_kilobits < other_kilobits);
        ConversionSettings of_the_other = read_conversion_settings();
        of_the_other.of(AudioFormat::mp3).kilobits = other_kilobits;
        save_conversion_settings(of_the_other);
        const QString size_shown = size();
        const QString space_shown = space_text();
        m_drives->announce();
        QCOMPARE(size(), size_shown);
        QCOMPARE(space_text(), space_shown);

        // The dialog is filled from the file, so that "Use" writes nothing of the other window away, and what it shows is
        // what the window goes by from then on, also after Cancel.
        int shown_kilobits = 0;
        in_settings([&shown_kilobits](ConversionDialog& dialog) {
            shown_kilobits = dialog.settings().of(AudioFormat::mp3).kilobits;
            button_in(dialog, u"Cancel"_s)->click();
        });
        QCOMPARE(shown_kilobits, other_kilobits);
        QVERIFY2(size() != size_shown, qPrintable(size_shown));
        QVERIFY2(space_text() != space_shown, qPrintable(space_shown));

        // The other window goes back to the lower one: the write here converts by what this window shows.
        of_the_other.of(AudioFormat::mp3).kilobits = chosen_kilobits;
        save_conversion_settings(of_the_other);
        // Opened while the window is at work, here looking at dropped files, the dialog leaves the window alone: a write
        // that runs goes on by the settings it began with.
        const QString size_at_work = size();
        drop({make_source(u"new"_s, "1")}, 0);
        QVERIFY(is_working());
        in_settings([](ConversionDialog& dialog) { button_in(dialog, u"Cancel"_s)->click(); });
        QTRY_VERIFY(!is_working());
        QCOMPARE(size(), size_at_work);
        answer(u"Delete and write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        // The converted copy is nearer to the size of the bit rate shown here than to that of the one in the file.
        constexpr int bytes_a_second_of_a_kilobit = 125;
        constexpr int song_seconds = 5;
        const qint64 halfway = qint64{chosen_kilobits + other_kilobits} / 2 * bytes_a_second_of_a_kilobit * song_seconds;
        const qint64 written = QFileInfo(m_root + u"/song.mp3"_s).size();
        QVERIFY2(written > halfway, qPrintable(QString::number(written)));
    }

    void image_the_convert_commands_need_a_song_and_ffmpeg() {
        plug_in_image_with_audio({"a.txt"}, {"song.flac"});
        const QAction* to_mp3 = action(u"To &MP3"_s);
        const QAction* missing = action(u"Needs the program ffmpeg: install the package ffmpeg (on Fedora ffmpeg-free)"_s);
        choose({u"a.txt"_s});
        QVERIFY(!to_mp3->isEnabled());
        choose({u"song.flac"_s});
        QCOMPARE(to_mp3->isEnabled(), can_convert());
        QVERIFY(action(u"Conversion &settings…"_s)->isEnabled());
        // Without the program on the PATH: greyed, with the line that says what to install.
        const QByteArray path = qgetenv("PATH");
        qputenv("PATH", QFile::encodeName(m_files.filePath(u"nothing-here"_s)));
        choose({u"a.txt"_s});
        choose({u"song.flac"_s});
        const bool greyed = !to_mp3->isEnabled() && missing->isVisible() && !missing->isEnabled();
        qputenv("PATH", path);
        QVERIFY(greyed);
        choose({u"a.txt"_s});
        choose({u"song.flac"_s});
        QCOMPARE(missing->isVisible(), !can_convert());
    }

    void image_converts_a_song_of_the_stick_after_a_question() {
        if (!can_convert()) {
            QSKIP("ffmpeg is not installed");
        }
        plug_in_image_with_audio({"a"}, {"song.flac", "song.ogg"});
        choose({u"song.flac"_s, u"song.ogg"_s});
        action(u"To &MP3"_s)->trigger();
        QCOMPARE(listed(), u"song.mp3 song.ogg a"_s);
        const int flac = entry(u"song.mp3"_s);
        QCOMPARE(m_window->model().index_of(flac, DriveModel::mark_column).data().toString(), u"Converted"_s);
        // Two songs of one name cannot both be song.mp3: the second is named as left out.
        QVERIFY(shows_part(u"Not converted: song.ogg, as the new name could not be used here"_s));
        // An Ogg Vorbis song to MP3 goes from lossy to lossy: told in its tooltip.
        m_window->model().undo_stack().undo();
        choose({u"song.ogg"_s});
        action(u"To &MP3"_s)->trigger();
        const int ogg = entry(u"song.mp3"_s);
        QVERIFY(m_window->model().index_of(ogg, DriveModel::format_column).data(Qt::ToolTipRole).toString().contains(
            u"Both formats are lossy"_s));
        QCOMPARE(m_window->model().index_of(ogg, DriveModel::format_column).data().toString(), u"Ogg Vorbis → MP3"_s);
        choose({u"song.flac"_s});
        action(u"To &FLAC"_s)->trigger();
        QVERIFY(shows_part(u"Not converted: 1 audio file in FLAC already"_s));
        // The question names the conversions and the originals that go.
        m_before_answer = [] {
            const auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (box == nullptr) {
                QTest::qFail("no question is open", __FILE__, __LINE__);
                return;
            }
            QVERIFY(box->text().contains(u"1 audio file will be converted to MP3."_s));
            QVERIFY(box->text().contains(u"lose a little more of their sound"_s));
            QVERIFY(box->text().contains(u"1 audio file on the stick or card will be replaced by its converted copy"_s));
            QCOMPARE(box->detailedText(), u"song.ogg (replaced by its converted copy)"_s);
        };
        QStringList progress_texts;
        auto* bar = m_window->findChild<QProgressBar*>(u"progress"_s);
        connect(bar, &QProgressBar::valueChanged, this, [this, &progress_texts] {
            for (const auto* label : m_window->findChildren<QLabel*>()) {
                if (label->isVisible() && label->text().startsWith(u"Converting"_s)) {
                    progress_texts.append(label->text());
                }
            }
        });
        answer(u"Delete and write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        bar->disconnect(this);
        QVERIFY(progress_texts.contains(u"Converting song.ogg on this computer…"_s));
        QCOMPARE(on_image::listed(m_root.toStdString()), u"song.flac song.mp3 a"_s);
        QCOMPARE(read_audio_tags((m_root + u"/song.mp3"_s).toStdString())->format, AudioFormat::mp3);
        QVERIFY(!m_window->model().arrangement().differs_from_drive());
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    void image_a_song_in_the_format_already_is_named_as_not_converted_data() {
        QTest::addColumn<bool>("written");
        QTest::addColumn<bool>("behind_the_question");
        QTest::newRow("its titles come") << false << false;
        QTest::newRow("written before they come") << true << false;
        QTest::newRow("they come behind the question before the write") << true << true;
    }

    // Marked for the format it is in while its titles are still being read.
    void image_a_song_in_the_format_already_is_named_as_not_converted() {
        QFETCH(const bool, written);
        QFETCH(const bool, behind_the_question);
        if (!can_convert()) {
            QSKIP("ffmpeg is not installed");
        }
        AudioTagsGate gate;
        plug_in_image_with_audio({"a"}, {"song.m4a"});
        QTRY_VERIFY(gate.holds());
        choose({u"song.m4a"_s});
        action(u"To &AAC (.m4a)"_s)->trigger();
        const auto marked = [this] {
            return m_window->model().index_of(entry(u"song.m4a"_s), DriveModel::mark_column).data().toString();
        };
        QCOMPARE(marked(), u"Converted"_s);
        const QString told = u"Not converted: 1 audio file in AAC already."_s;
        if (behind_the_question) {
            m_before_answer = [this, &gate, &told] {
                gate.open();
                QTRY_VERIFY_WITH_TIMEOUT(shows_part(told), wait_milliseconds);
            };
        }
        if (written) {
            answer(u"Delete and write"_s);
            press(u"Write"_s);
        }
        gate.open();
        if (written) {
            QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        }
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(told), short_wait_milliseconds);
        QCOMPARE(marked(), QString());
        QVERIFY(!button(u"Write"_s)->isEnabled());
        QVERIFY(on_image::read_file(fs::path(m_root.toStdString()) / "song.m4a") ==
                on_image::read_file(fs::path(TIDYSTICK_TESTS) / "audio/song.m4a"));
    }

    // Deleted before its titles came: nothing is said of it.
    void image_a_deleted_song_in_the_format_already_is_not_named() {
        AudioTagsGate gate;
        plug_in_image_with_audio({"a"}, {"song.m4a"});
        QTRY_VERIFY(gate.holds());
        const int song = entry(u"song.m4a"_s);
        static_cast<void>(m_window->model().convert({song}, AudioFormat::aac));
        m_window->model().delete_entries({song});
        gate.open();
        QTRY_VERIFY(m_window->model().arrangement().tags(song).has_value());
        QVERIFY(!shows_part(u"Not converted"_s));
    }

    // Stopped when the renamed folder is in place and the song not converted yet: the deleted song of its new name, of one
    // time with it, is not taken for its converted copy.
    void image_a_stopped_write_keeps_a_song_that_is_still_to_be_converted() {
        if (!can_convert()) {
            QSKIP("ffmpeg is not installed");
        }
        const fs::path album = fs::path(m_root.toStdString()) / "Album";
        const fs::path audio = fs::path(TIDYSTICK_TESTS) / "audio";
        fs::create_directory(album);
        fs::copy_file(audio / "cbr.mp3", album / "song.mp3");
        fs::copy_file(audio / "song.flac", album / "song.flac");
        fs::last_write_time(album / "song.mp3", fs::last_write_time(album / "song.flac"));
        plug_in_image({});
        m_window->model().delete_entries({entry(u"song.mp3"_s)});
        static_cast<void>(m_window->model().convert({entry(u"song.flac"_s)}, AudioFormat::mp3));
        QVERIFY(m_window->model().rename(entry(u"Album"_s), u"Best"_s));
        constexpr std::size_t large = std::size_t{20} << 20U;
        drop({make_source(u"1"_s, std::string(large, 'x')), make_source(u"2"_s, std::string(large, 'y'))}, 0);
        QTRY_COMPARE(listed(), u"1 2 Best(song.mp3 song.mp3)"_s);
        QTimer until_renamed;
        connect(&until_renamed, &QTimer::timeout, this, [this, &until_renamed] {
            if (QFileInfo::exists(m_root + u"/Best"_s)) {
                until_renamed.stop();
                button(u"Stop"_s)->click();
            }
        });
        until_renamed.start(0);
        answer(u"Delete and write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"Stopped. What was written"_s), wait_milliseconds);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        QCOMPARE(m_window->model().arrangement().conversions().size(), std::size_t{1});
        QVERIFY(QFileInfo::exists(m_root + u"/Best/song.flac"_s));
        answer(u"Delete and write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"1 2 Best(song.mp3)"_s);
        QVERIFY(on_image::read_file(fs::path(m_root.toStdString()) / "Best/song.mp3") != on_image::read_file(audio / "cbr.mp3"));
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    void image_a_song_that_cannot_be_converted_is_named_and_the_rest_written() {
        if (!can_convert()) {
            QSKIP("ffmpeg is not installed");
        }
        plug_in_image({"a"});
        drop({make_source(u"bad.wav"_s, "no song")}, 1);
        QTRY_COMPARE(listed(), u"a bad.wav"_s);
        choose({u"bad.wav"_s});
        action(u"To &MP3"_s)->trigger();
        QCOMPARE(listed(), u"a bad.mp3"_s);
        // A conversion is asked about before the write, even with nothing to delete.
        answer(u"Write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"could not be converted, so they were left out: bad.wav"_s), wait_milliseconds);
        QVERIFY(shows_part(u"is written"_s));
        QTRY_COMPARE(listed(), u"a"_s);
        QCOMPARE(on_image::listed(m_root.toStdString()), u"a"_s);
        press(u"Eject"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows(u"Safe to unplug"_s), wait_milliseconds);
    }

    // A folder of long titles opened beside short names once took the names' room.
    void names_keep_their_width_beside_long_titles() {
        constexpr int list_width = 800;
        constexpr int narrow_list_width = 300;
        constexpr int least_name = 128;
        constexpr int short_name = 200;
        constexpr int long_name = 400;
        constexpr int short_title = 150;
        constexpr int long_title = 500;
        constexpr int change_width = 60;
        constexpr int track_width = 40;
        constexpr int length_width = 40;
        constexpr int date_width = 80;
        constexpr int left = list_width - change_width - track_width - length_width - date_width;
        const auto wanted = [&](int name, int title) {
            return std::vector<int>{name, change_width, title, track_width, length_width, date_width};
        };
        const auto share = [&](int width, int name, int title, int title_column = DriveModel::title_column) {
            const std::vector<int> widths =
                DriveView::share_widths(width, wanted(name, title), DriveModel::name_column, title_column, least_name);
            return std::pair{widths[DriveModel::name_column], widths[DriveModel::title_column]};
        };
        // Both fit: the title what it holds, the name the rest.
        QCOMPARE(share(list_width, short_name, short_title), std::pair(left - short_title, short_title));
        // Long titles: the name keeps what it holds, the title gets the rest.
        QCOMPARE(share(list_width, short_name, long_title), std::pair(short_name, left - short_name));
        // Both long: the title gets its least share.
        constexpr int least_title = static_cast<int>(left * DriveView::title_share);
        QCOMPARE(share(list_width, long_name, long_title), std::pair(left - least_title, least_title));
        // No title column (hidden, so it wants nothing): the name takes all of it.
        QCOMPARE(share(list_width, short_name, 0, -1).first, left);
        // A narrow list: the name stays readable and the list scrolls sideways.
        QCOMPARE(share(narrow_list_width, long_name, long_title).first, least_name);
    }

    // Fresh settings: the Change column is first, the format and the size behind the length, and the sections can be
    // dragged.
    void list_columns_default_to_change_first() {
        const auto restore_header = clear_settings(column_keys());
        m_window = std::make_unique<MainWindow>(*m_drives);
        m_window->show();
        auto* header = view()->header();
        QVERIFY(header->sectionsMovable());
        QCOMPARE(header->sectionResizeMode(DriveModel::name_column), QHeaderView::Interactive);
        QCOMPARE(header->visualIndex(DriveModel::mark_column), 0);
        QCOMPARE(header->visualIndex(DriveModel::name_column), 1);
        QCOMPARE(visual_order(), std::vector<int>(DriveView::default_order.begin(), DriveView::default_order.end()));
    }

    // A real mouse drag moves the name column header like any other: into the first position and out of it again
    // (Qt refuses to drag logical column 0 unless the header's first section is movable).
    void list_columns_drag_name_header() {
        const auto restore_header = clear_settings(column_keys());
        m_window = std::make_unique<MainWindow>(*m_drives);
        m_window->show();
        auto* header = view()->header();
        QCOMPARE(header->visualIndex(DriveModel::name_column), 1);
        const auto drag = [header](int logical, int to_x) {
            const int from = header->sectionViewportPosition(logical) + header->sectionSize(logical) / 2;
            QTest::mousePress(header->viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(from, header->height() / 2));
            QTest::mouseMove(header->viewport(), QPoint(to_x, header->height() / 2));
            QTest::mouseRelease(header->viewport(), Qt::LeftButton, Qt::NoModifier, QPoint(to_x, header->height() / 2));
        };
        // The drop lands this far inside the mark section, so it is unambiguous which side of it the name goes to.
        constexpr int inside_section = 2;
        // Drag the name header in front of the mark column.
        drag(DriveModel::name_column, header->sectionViewportPosition(DriveModel::mark_column) + inside_section);
        QTRY_COMPARE(header->visualIndex(DriveModel::name_column), 0);
        // And out of the first position again.
        drag(DriveModel::name_column, header->sectionViewportPosition(DriveModel::mark_column) + header->sectionSize(DriveModel::mark_column) - inside_section);
        QTRY_COMPARE(header->visualIndex(DriveModel::name_column), 1);
    }


    // Fresh settings: the shown columns fit the list's width, none takes the whole window (showing a column makes
    // Qt resize it, which is no width the user dragged to).
    void image_list_columns_default_widths_fit_the_list() {
        const auto restore_header = clear_settings(column_keys());
        plug_in_image({"01 - A Song With A Rather Long Title For Testing.mp3", "02 - Another Longish Title Here.flac",
                       "readme.txt", "Some Folder Name/"});
        constexpr int window_width = 1000;
        constexpr int window_height = 600;
        m_window->resize(window_width, window_height);
        auto* header = view()->header();
        auto shown_width = [this, header] {
            int shown = 0;
            for (int column = 0; column < DriveModel::column_count; ++column) {
                if (!view()->isColumnHidden(column)) {
                    shown += header->sectionSize(column);
                }
            }
            return shown;
        };
        QTRY_COMPARE(shown_width(), view()->viewport()->width());
        QCOMPARE(view()->horizontalScrollBar()->maximum(), 0);
        // The same floor the view keeps for the names (least_name_characters in drive_view.cpp, file-local there).
        constexpr int least_name_characters = 16;
        QVERIFY(header->sectionSize(DriveModel::name_column) >= header->fontMetrics().averageCharWidth() * least_name_characters);
    }

    // A layout saved by 1.0 (six columns, no column count, its weights as one flat list, which 1.0 could not read
    // back): its columns keep their places, the new ones come behind the length at the width they ask for, as on fresh
    // settings. Saved again, the layout is whole and its weights are read back.
    void a_layout_saved_by_1_0_loads_with_the_new_columns_at_their_default_widths() {
        const auto restore_header = clear_settings(column_keys());
        // Version 1.0's columns: name, change, title, track, length, date.
        constexpr int columns_of_1_0 = 6;
        constexpr int date_of_1_0 = 5;
        constexpr double date_weight = 0.3;
        constexpr int date_width = 200;
        QStandardItemModel old_model(0, columns_of_1_0);
        QHeaderView old_header(Qt::Horizontal);
        old_header.setModel(&old_model);
        old_header.moveSection(old_header.visualIndex(DriveModel::mark_column), 0);
        old_header.resizeSection(date_of_1_0, date_width);
        {
            QSettings settings;
            settings.setValue(u"window/list_header"_s, old_header.saveState());
            settings.setValue(u"window/list_header_weights"_s, QVariantList{date_of_1_0, date_weight});
        }
        m_window = std::make_unique<MainWindow>(*m_drives);
        m_window->show();
        QCOMPARE(visual_order(), std::vector<int>(DriveView::default_order.begin(), DriveView::default_order.end()));
        auto* header = view()->header();
        // Of the window shown at the time.
        const auto wanted = [this](int column) {
            return std::max(view()->header()->sectionSizeHint(column),
                            static_cast<const QAbstractItemView*>(view())->sizeHintForColumn(column));
        };
        // The size gets what it asks for, the date too, as 1.0 showed it (the format is hidden without audio).
        QTRY_COMPARE(header->sectionSize(DriveModel::size_column), wanted(DriveModel::size_column));
        QTRY_COMPARE(header->sectionSize(DriveModel::date_column), wanted(DriveModel::date_column));
        QVERIFY(view()->isColumnHidden(DriveModel::format_column));
        // A width dragged to saves the whole layout, with its count and the weight as a pair.
        constexpr int change_width = 111;
        header->resizeSection(DriveModel::mark_column, change_width);
        const QSettings settings;
        QCOMPARE(settings.value(u"window/list_header_columns"_s).toInt(), static_cast<int>(DriveModel::column_count));
        const QVariantList weights = settings.value(u"window/list_header_weights"_s).toList();
        QCOMPARE(weights.size(), 1);
        QCOMPARE(weights.front().toList().size(), 2);
        QCOMPARE(weights.front().toList().front().toInt(), static_cast<int>(DriveModel::mark_column));
        const double change_weight = weights.front().toList().back().toDouble();
        m_window = std::make_unique<MainWindow>(*m_drives);
        m_window->show();
        QCOMPARE(visual_order(), std::vector<int>(DriveView::default_order.begin(), DriveView::default_order.end()));
        QCOMPARE(view()->header()->sectionSize(DriveModel::mark_column), change_width);
        // The weight was read back: the Change column holds its share of the list, not the width it asks for.
        QTRY_COMPARE(view()->header()->sectionSize(DriveModel::mark_column),
                     std::max(wanted(DriveModel::mark_column),
                              static_cast<int>(std::lround(change_weight * view()->viewport()->width()))));
        QVERIFY(change_weight * view()->viewport()->width() > wanted(DriveModel::mark_column));
    }

    // A section moved and one resized: a window that reads the settings anew shows both as they were left.
    void list_columns_keep_order_and_widths() {
        const auto restore_header = clear_settings(column_keys());
        auto* header = view()->header();
        header->moveSection(header->visualIndex(DriveModel::name_column), 0);
        constexpr int change_width = 123;
        header->resizeSection(DriveModel::mark_column, change_width);
        m_window = std::make_unique<MainWindow>(*m_drives);
        m_window->show();
        auto* reread = view()->header();
        QCOMPARE(reread->visualIndex(DriveModel::name_column), 0);
        QCOMPARE(reread->visualIndex(DriveModel::mark_column), 1);
        QCOMPARE(reread->sectionSize(DriveModel::mark_column), change_width);
    }

    // The widths follow what the list shows, its size and its font, not only the reading of the drive.
    void image_columns_follow_the_list() {
        plug_in_image({"plain"});
        auto* view = m_window->findChild<DriveView*>();
        const auto shared_whole = [view] {
            int sum = 0;
            for (int column = 0; column < DriveModel::column_count; ++column) {
                sum += view->isColumnHidden(column) ? 0 : view->header()->sectionSize(column);
            }
            return sum == view->viewport()->width();
        };
        const auto date_fits = [view] {
            return view->header()->sectionSize(DriveModel::date_column) >=
                   view->header()->sectionSizeHint(DriveModel::date_column);
        };
        QTRY_VERIFY(shared_whole());
        drop({QStringLiteral(TIDYSTICK_TESTS "/audio/song.flac")}, 0);
        QTRY_VERIFY(!view->isColumnHidden(DriveModel::title_column));
        QTRY_VERIFY(shared_whole());
        constexpr int wider_by = 200;
        m_window->resize(m_window->width() + wider_by, m_window->height());
        QTRY_VERIFY(shared_whole());
        constexpr int font_factor = 2;
        QFont bigger = view->font();
        bigger.setPointSizeF(bigger.pointSizeF() * font_factor);
        view->setFont(bigger);
        QTRY_VERIFY(date_fits());
    }

    void image_shows_titles_where_there_is_audio() {
        plug_in_image({"plain"});
        auto* view = m_window->findChild<DriveView*>();
        QVERIFY(view->isColumnHidden(DriveModel::title_column));
        QVERIFY(view->isColumnHidden(DriveModel::format_column));
        QVERIFY(!view->isColumnHidden(DriveModel::size_column));
        QVERIFY(!action(u"By track n&umber"_s)->isEnabled());
        drop({QStringLiteral(TIDYSTICK_TESTS "/audio/song.flac")}, 0);
        QTRY_COMPARE(listed(), u"song.flac plain"_s);
        QVERIFY(!view->isColumnHidden(DriveModel::title_column));
        const auto cell = [this](int column) { return m_window->model().index(0, column).data().toString(); };
        const auto restore = english_numbers();
        QTRY_COMPARE(cell(DriveModel::title_column), u"Prší, prší"_s);
        QCOMPARE(cell(DriveModel::track_column), u"2-3"_s);
        QCOMPARE(cell(DriveModel::length_column), u"0:05"_s);
        QCOMPARE(cell(DriveModel::format_column), u"FLAC"_s);
        QCOMPARE(cell(DriveModel::size_column), u"8.9 kB"_s);
        QVERIFY(!view->isColumnHidden(DriveModel::format_column));
        QVERIFY(!view->isColumnHidden(DriveModel::size_column));
        QTRY_VERIFY(action(u"By track n&umber"_s)->isEnabled());
    }

    // The format as the contents tell it, also under another audio ending; none for what is no audio. The size of
    // every file, right-aligned.
    void format_and_size_of_every_audio_format() {
        const QTemporaryDir drive;
        QVERIFY(drive.isValid());
        const std::vector<std::pair<std::string, QString>> expected{
            {"alac.m4a", u"ALAC"_s},  {"cbr.mp3", u"MP3"_s},   {"id3.wav", u"WAV"_s},
            {"song.aac", u"AAC"_s},   {"song.aiff", u"AIFF"_s}, {"song.flac", u"FLAC"_s},
            {"song.m4a", u"AAC"_s},   {"song.ogg", u"Ogg Vorbis"_s}, {"song.opus", u"Opus"_s},
            {"song.wav", u"WAV"_s},   {"song.wma", u"WMA"_s},  {"song.wv", u"WavPack"_s},
            {"vbr.mp3", u"MP3"_s}};
        const fs::path root = drive.path().toStdString();
        const fs::path audio = fs::path(TIDYSTICK_TESTS) / "audio";
        for (const auto& [name, format] : expected) {
            fs::copy_file(audio / name, root / name);
        }
        // A FLAC file named as an MP3 one, text named as an MP3 file, and a file that is no audio.
        fs::copy_file(audio / "song.flac", root / "flac named.mp3");
        std::ofstream(root / "text named.mp3") << "not a song";
        std::ofstream(root / "notes.txt") << "notes";
        const auto restore = english_numbers();
        DriveModel model;
        model.set_arrangement(Arrangement(read_contents(root)));
        const auto row_of = [&model](const QString& name) {
            for (int row = 0; row < model.rowCount(); ++row) {
                if (model.index(row, DriveModel::name_column).data().toString() == name) {
                    return row;
                }
            }
            return -1;
        };
        for (int row = 0; row < model.rowCount(); ++row) {
            const int entry = DriveModel::entry_of(model.index(row, DriveModel::name_column));
            model.set_tags(entry, read_audio_tags(root / model.arrangement().name(entry).toStdString()));
        }
        const auto cell = [&](const QString& name, int column) {
            return model.index(row_of(name), column).data().toString();
        };
        for (const auto& [name, format] : expected) {
            const QString shown = QString::fromStdString(name);
            QCOMPARE(cell(shown, DriveModel::format_column), format);
            QCOMPARE(cell(shown, DriveModel::size_column), file_size_text(fs::file_size(root / name)));
        }
        QCOMPARE(cell(u"flac named.mp3"_s, DriveModel::format_column), u"FLAC"_s);
        QCOMPARE(cell(u"text named.mp3"_s, DriveModel::format_column), QString());
        QCOMPARE(cell(u"notes.txt"_s, DriveModel::format_column), QString());
        QCOMPARE(cell(u"notes.txt"_s, DriveModel::size_column), u"5 bytes"_s);
        QCOMPARE(model.index(row_of(u"notes.txt"_s), DriveModel::size_column).data(Qt::TextAlignmentRole).toInt(),
                 static_cast<int>(Qt::AlignRight | Qt::AlignVCenter));
        QCOMPARE(model.headerData(DriveModel::format_column, Qt::Horizontal, Qt::DisplayRole).toString(), u"Format"_s);
        QCOMPARE(model.headerData(DriveModel::size_column, Qt::Horizontal, Qt::DisplayRole).toString(), u"Size"_s);
    }

    // A folder holds what the write leaves in it: new files counted, files to be deleted not; a row to be deleted
    // shows what it takes now. Undone, the sizes are as before.
    void a_folders_size_is_what_the_write_leaves() {
        const QTemporaryDir drive;
        QVERIFY(drive.isValid());
        const fs::path root = drive.path().toStdString();
        constexpr std::size_t kept_bytes = 1500;
        constexpr std::size_t deleted_bytes = 2500;
        constexpr std::size_t new_bytes = 3000;
        fs::create_directory(root / "album");
        std::ofstream(root / "album" / "kept") << std::string(kept_bytes, 'k');
        std::ofstream(root / "album" / "deleted") << std::string(deleted_bytes, 'd');
        std::ofstream(root / "album" / "inner") << std::string();
        const QString coming = make_source(u"coming"_s, std::string(new_bytes, 'c'));
        const auto restore = english_numbers();
        DriveModel model;
        model.set_arrangement(Arrangement(read_contents(root)));
        const QModelIndex album = model.index(0, DriveModel::name_column);
        QCOMPARE(album.data().toString(), u"album"_s);
        const int album_entry = DriveModel::entry_of(album);
        const auto size_of = [&model](int entry) { return model.index_of(entry, DriveModel::size_column).data().toString(); };
        const auto entry_named = [&model, album_entry](const QString& name) {
            for (const int child : model.arrangement().children(album_entry)) {
                if (model.arrangement().name(child) == name) {
                    return child;
                }
            }
            return no_entry;
        };
        QCOMPARE(size_of(album_entry), u"4.0 kB"_s);
        QCOMPARE(size_of(entry_named(u"inner"_s)), u"0 bytes"_s);
        model.add(collect({coming.toStdString()}, {}), album_entry, 0, DuplicatePolicy::leave_out);
        model.delete_entries({entry_named(u"deleted"_s)});
        QCOMPARE(size_of(album_entry), u"4.5 kB"_s);
        QCOMPARE(size_of(entry_named(u"coming"_s)), u"3.0 kB"_s);
        QCOMPARE(size_of(entry_named(u"deleted"_s)), u"2.5 kB"_s);
        // A folder to be deleted shows what it takes on the drive now: the new file in it is not copied.
        model.delete_entries({album_entry});
        QCOMPARE(size_of(album_entry), u"4.0 kB"_s);
        model.undo_stack().undo();
        model.undo_stack().undo();
        model.undo_stack().undo();
        QCOMPARE(size_of(album_entry), u"4.0 kB"_s);
    }

    // The free space's units, one decimal below 10 of a unit, rounded at the half; never 1000 of a unit.
    void file_sizes_at_the_unit_boundaries_data() {
        QTest::addColumn<qint64>("bytes");
        QTest::addColumn<QString>("shown");
        // What is shown at each byte count.
        struct Boundary {
            const char* row;
            qint64 bytes;
            const char16_t* shown;
        };
        constexpr std::array boundaries{
            Boundary{"none", 0, u"0 bytes"},
            Boundary{"bytes", 999, u"999 bytes"},
            Boundary{"a kilobyte", 1000, u"1.0 kB"},
            Boundary{"below ten, down", 9949, u"9.9 kB"},
            Boundary{"below ten, up to ten", 9950, u"10 kB"},
            Boundary{"ten", 10'000, u"10 kB"},
            Boundary{"whole, down", 15'499, u"15 kB"},
            Boundary{"whole, up", 15'500, u"16 kB"},
            Boundary{"below a megabyte", 999'499, u"999 kB"},
            Boundary{"up to a megabyte", 999'500, u"1.0 MB"},
            Boundary{"a megabyte", 1'000'000, u"1.0 MB"},
            Boundary{"megabytes", 4'560'000, u"4.6 MB"},
            Boundary{"up to a gigabyte", 999'999'999, u"1.0 GB"},
            Boundary{"gigabytes", 31'914'983'424, u"32 GB"},
            Boundary{"terabytes", 2'000'398'934'016, u"2.0 TB"},
        };
        for (const Boundary& one : boundaries) {
            QTest::newRow(one.row) << one.bytes << QString::fromUtf16(one.shown);
        }
        QTest::newRow("largest") << std::numeric_limits<qint64>::max() << u"9.2 EB"_s;
    }

    void file_sizes_at_the_unit_boundaries() {
        QFETCH(const qint64, bytes);
        QFETCH(const QString, shown);
        const auto restore = english_numbers();
        QCOMPARE(file_size_text(static_cast<std::uintmax_t>(bytes)), shown);
    }

    // The new headers in Slovak and German.
    void format_and_size_headers_in_every_language_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<QString>("format");
        QTest::addColumn<QString>("size");
        QTest::newRow("sk") << u"sk"_s << u"Formát"_s << u"Veľkosť"_s;
        QTest::newRow("de") << u"de"_s << u"Format"_s << u"Größe"_s;
    }

    void format_and_size_headers_in_every_language() {
        QFETCH(const QString, language);
        QFETCH(const QString, format);
        QFETCH(const QString, size);
        QTranslator translator;
        QVERIFY(translator.load(u"tidystick_"_s + language, u":/i18n"_s));
        QCoreApplication::installTranslator(&translator);
        const auto remove = qScopeGuard([&translator] { QCoreApplication::removeTranslator(&translator); });
        const DriveModel model;
        QCOMPARE(model.headerData(DriveModel::format_column, Qt::Horizontal, Qt::DisplayRole).toString(), format);
        QCOMPARE(model.headerData(DriveModel::size_column, Qt::Horizontal, Qt::DisplayRole).toString(), size);
    }

    // ---- The audio preview bar ----

    // A drive remounted at another folder stops the preview: its path is under the old one.
    void image_audio_bar_stops_when_the_drive_is_remounted_elsewhere() {
        plug_in_image_with_audio({}, {"song.flac"});
        choose({u"song.flac"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
        const QString elsewhere = m_files.filePath(u"elsewhere-with-a-preview"_s);
        // Left by an earlier run of the test in this process.
        fs::remove(elsewhere.toStdString());
        fs::create_symlink(m_root.toStdString(), elsewhere.toStdString());
        m_drives->drives[0].mount_point = elsewhere;
        m_drives->announce();
        QTRY_VERIFY(!preview_bar()->isEnabled());
        QCOMPARE(preview_bar()->source(), QUrl());
    }

    // The bar is there for an audio entry alone, with the file's title once its tags are read.
    void image_audio_bar_shows_for_an_audio_entry_only() {
        plug_in_image_with_audio({"plain", "d/"}, {"song.flac"});
        QVERIFY(!preview_bar()->isEnabled());
        choose({u"song.flac"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
        QCOMPARE(preview_bar()->source(), QUrl::fromLocalFile(m_root + u"/song.flac"_s));
        // The title the file says about itself, when its tags are read.
        QTRY_COMPARE(preview_title()->text(), u"Prší, prší"_s);
        // A folder, or a file that is no audio, hides it and stops the player.
        choose({u"d"_s});
        QTRY_VERIFY(!preview_bar()->isEnabled());
        QCOMPARE(preview_bar()->playback_state(), QMediaPlayer::StoppedState);
        choose({u"plain"_s});
        QVERIFY(!preview_bar()->isEnabled());
        choose({u"song.flac"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
    }

    // The multimedia plugin is not loaded at startup: no player exists until an audio file is chosen, so the
    // plugin's probing (ffmpeg's banner, VDPAU, Vulkan, pipewire) prints nothing when the window opens.
    void the_media_plugin_loads_at_the_first_audio_file_only() {
        m_window = std::make_unique<MainWindow>(*m_drives);
        m_window->show();
        const auto has_class = [this](const char* name) {
            return std::ranges::any_of(preview_bar()->findChildren<QObject*>(),
                                       [name](const QObject* object) {
                                           return QByteArray(object->metaObject()->className()) == name;
                                       });
        };
        QVERIFY(!has_class("QMediaPlayer"));
        QVERIFY(!has_class("QAudioOutput"));
    }

    // The bar's buttons have an icon whatever the desktop's icon theme holds: Adwaita without the legacy icons has
    // none of these names, and the style's own drawings stand in there.
    void the_audio_bar_buttons_draw_when_the_theme_has_no_media_icons() {
        const QString theme_before = QIcon::themeName();
        // hicolor holds none of the media icon names.
        QIcon::setThemeName(u"hicolor"_s);
        const auto restore_theme = qScopeGuard([&theme_before] { QIcon::setThemeName(theme_before); });
        QVERIFY(QIcon::fromTheme(u"media-playback-start"_s).isNull());
        const AudioPreviewBar bar;
        for (const char* object_name : {"previewPlay", "previewRewind", "previewMute"}) {
            auto* button = bar.findChild<QAbstractButton*>(QLatin1String(object_name));
            QVERIFY(button);
            QVERIFY(!button->icon().isNull());
            QVERIFY(!button->icon().pixmap(QSize(16, 16)).isNull());
        }
    }

    // Choosing and playing an audio file prints nothing about the file on the console: the decoder's info-level
    // chatter ("Input #0, ...") is silenced through every libavutil the process has loaded.
    void image_audio_bar_is_quiet_on_the_console() {
        plug_in_image_with_audio({}, {"song.flac"});
        // stderr into a file for the choosing and the playing; restored whatever happens.
        const int console = dup(STDERR_FILENO);
        QTemporaryFile captured;
        QVERIFY(captured.open());
        QVERIFY(dup2(captured.handle(), STDERR_FILENO) != -1);
        const auto restore_console = qScopeGuard([console] {
            dup2(console, STDERR_FILENO);
            close(console);
        });
        choose({u"song.flac"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
        auto* play = preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s);
        QVERIFY(play);
        play->click();
        QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PlayingState);
        constexpr int let_the_decoder_speak_milliseconds = 200;
        QTest::qWait(let_the_decoder_speak_milliseconds);
        captured.seek(0);
        const QByteArray out = captured.readAll();
        QVERIFY2(!out.contains("Input #0"), out.constData());
        QVERIFY2(!out.contains("Stream #0"), out.constData());
        QVERIFY2(!out.contains("Duration:"), out.constData());
        // The plugin's one-time hardware probing (libvdpau, Mesa, pipewire) is captured and dropped at load.
        QVERIFY2(!out.contains("VDPAU"), out.constData());
        QVERIFY2(!out.contains("radv"), out.constData());
        QVERIFY2(!out.contains("spaVisitChoice"), out.constData());
    }

    // Play sends the file's sound to the output, Pause stops it, Play brings it back.
    void image_audio_bar_play_pause_toggles_the_player() {
        plug_in_image_with_audio({}, {tone_file});
        listen();
        choose({QString::fromLatin1(tone_file)});
        QTRY_VERIFY(preview_bar()->isEnabled());
        auto* play = preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s);
        QVERIFY(play);
        QCOMPARE(preview_bar()->playback_state(), QMediaPlayer::StoppedState);
        play->click();
        QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PlayingState);
        QCOMPARE(play->accessibleName(), u"Pause"_s);
        hear_the_tone();
        play->click();
        QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PausedState);
        QCOMPARE(play->accessibleName(), u"Play"_s);
        hear_nothing();
        play->click();
        QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PlayingState);
        hear_the_tone();
    }

    // Another window taking the focus pauses the preview, nothing more: the file, its place and the controls stay,
    // also through the reading again when the focus comes back, and Play goes on from there. No sound reaches the output
    // from the loss of the focus to Play, and then it is the file's again.
    void image_audio_bar_pauses_when_the_window_loses_focus() {
        plug_in_image_with_audio({}, {tone_file});
        listen();
        m_window->activateWindow();
        QTRY_VERIFY(m_window->isActiveWindow());
        choose({QString::fromLatin1(tone_file)});
        QTRY_VERIFY(preview_bar()->isEnabled());
        auto* play = preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s);
        QVERIFY(play);
        play->click();
        QTRY_VERIFY(preview_bar()->position() > 0);
        hear_the_tone();
        QWidget other;
        other.show();
        other.activateWindow();
        QTRY_VERIFY(!m_window->isActiveWindow());
        QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PausedState);
        const qint64 paused_at = preview_bar()->position();
        QVERIFY(paused_at > 0);
        QVERIFY(preview_bar()->isEnabled());
        hear_nothing();
        const QSignalSpy read_on_focus(m_window.get(), &MainWindow::drive_read_again);
        m_window->activateWindow();
        QTRY_VERIFY(m_window->isActiveWindow());
        // The reading again that the focus starts leaves an unchanged drive's preview as it was.
        QTRY_COMPARE(read_on_focus.count(), 1);
        QVERIFY(preview_bar()->isEnabled());
        QCOMPARE(preview_bar()->source(), QUrl::fromLocalFile(m_root + u"/"_s + QString::fromLatin1(tone_file)));
        QCOMPARE(preview_bar()->playback_state(), QMediaPlayer::PausedState);
        QCOMPARE(preview_bar()->position(), paused_at);
        hear_nothing();
        play->click();
        QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PlayingState);
        // It goes on from where it was paused, not from the start.
        QVERIFY(preview_bar()->position() >= paused_at);
        hear_the_tone();
    }

    // The position slider seeks by a click and by a drag; the player's own position moves it, not the other way.
    void image_audio_bar_position_slider_seeks() {
        plug_in_image_with_audio({}, {"song.flac"});
        choose({u"song.flac"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
        QTRY_VERIFY(preview_bar()->duration() > 0);
        auto* position = preview_bar()->findChild<QSlider*>(u"previewPosition"_s);
        QVERIFY(position);
        preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s)->click();
        QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PlayingState);
        constexpr int quarters = 4;
        constexpr int dragged_to = 3;
        // The groove is a little narrower than the widget, so a tenth of the length is the room the place may miss by.
        constexpr int tolerance_share = 10;
        // Paused before the drag, so that the position cannot reach the target by playback alone.
        preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s)->click();
        QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PausedState);
        const qint64 sought = preview_bar()->duration() * dragged_to / quarters;
        const qint64 tolerance = preview_bar()->duration() / tolerance_share;
        const QPoint middle(position->width() / 2, position->height() / 2);
        const QPoint at(position->width() * dragged_to / quarters, position->height() / 2);
        QTest::mousePress(position, Qt::LeftButton, {}, middle);
        QTest::mouseMove(position, at);
        QTest::mouseRelease(position, Qt::LeftButton, {}, at);
        QTRY_VERIFY2(preview_bar()->position() >= sought - tolerance && preview_bar()->position() <= sought + tolerance,
                     qPrintable(u"position %1, sought %2"_s.arg(preview_bar()->position()).arg(sought)));
        // A click alone seeks as well.
        constexpr int clicked_to = 1;
        const qint64 sought_by_click = preview_bar()->duration() * clicked_to / quarters;
        const QPoint clicked(position->width() * clicked_to / quarters, position->height() / 2);
        QTest::mousePress(position, Qt::LeftButton, {}, clicked);
        QTest::mouseRelease(position, Qt::LeftButton, {}, clicked);
        QTRY_VERIFY2(preview_bar()->position() >= sought_by_click - tolerance &&
                         preview_bar()->position() <= sought_by_click + tolerance,
                     qPrintable(u"position %1, sought %2"_s.arg(preview_bar()->position()).arg(sought_by_click)));
    }

    void image_audio_bar_volume_slider_sets_the_output_volume_and_keeps_it() {
        plug_in_image_with_audio({}, {"song.flac"});
        choose({u"song.flac"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
        auto* volume = preview_bar()->findChild<QSlider*>(u"previewVolume"_s);
        QVERIFY(volume);
        constexpr int volume_steps_of_test = 100;
        constexpr int set_to = 30;
        constexpr float volume_tolerance = 0.001F;
        // The slider is logarithmic in loudness; the output gets the linear volume that loudness is.
        const float wanted = QtAudio::convertVolume(static_cast<float>(set_to) / volume_steps_of_test,
                                                     QtAudio::LogarithmicVolumeScale, QtAudio::LinearVolumeScale);
        const auto restore_volume = clear_settings({u"audio/volume"_s});
        volume->setValue(set_to);
        QTRY_VERIFY(qAbs(preview_bar()->output_volume() - wanted) < volume_tolerance);
        QCOMPARE(QSettings().value(u"audio/volume"_s).toFloat(), wanted);
        // A bar made anew reads the volume back.
        const AudioPreviewBar fresh;
        QVERIFY(qAbs(fresh.output_volume() - wanted) < volume_tolerance);
    }

    // The mute button toggles the output between the volume and zero, and swaps its icon; what reaches the output is the
    // file's sound at the volume, and silence while muted.
    void image_audio_bar_mute_button_toggles_mute() {
        plug_in_image_with_audio({}, {tone_file});
        listen();
        choose({QString::fromLatin1(tone_file)});
        QTRY_VERIFY(preview_bar()->isEnabled());
        auto* mute = preview_bar()->findChild<QAbstractButton*>(u"previewMute"_s);
        QVERIFY(mute);
        auto* volume = preview_bar()->findChild<QSlider*>(u"previewVolume"_s);
        QVERIFY(volume);
        constexpr int volume_steps_of_test = 100;
        constexpr int set_to = 50;
        constexpr float volume_tolerance = 0.001F;
        const auto restore_volume = clear_settings({u"audio/volume"_s});
        volume->setValue(set_to);
        const float wanted = QtAudio::convertVolume(static_cast<float>(set_to) / volume_steps_of_test,
                                                     QtAudio::LogarithmicVolumeScale, QtAudio::LinearVolumeScale);
        QTRY_VERIFY(qAbs(preview_bar()->output_volume() - wanted) < volume_tolerance);
        auto* play = preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s);
        QVERIFY(play);
        play->click();
        QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PlayingState);
        hear_the_tone();
        QCOMPARE(mute->accessibleName(), u"Mute"_s);
        mute->click();
        QTRY_VERIFY(qAbs(preview_bar()->output_volume()) < volume_tolerance);
        QCOMPARE(mute->accessibleName(), u"Unmute"_s);
        // The file plays on, to the output, as silence: what was buffered before the mute plays out first.
        QCOMPARE(preview_bar()->playback_state(), QMediaPlayer::PlayingState);
        hear_nothing();
        mute->click();
        QTRY_VERIFY(qAbs(preview_bar()->output_volume() - wanted) < volume_tolerance);
        QCOMPARE(mute->accessibleName(), u"Mute"_s);
        hear_the_tone();
    }

    // The volume slider changes the level that reaches the output: the file's sine arrives at a level that follows the
    // output volume, so a lower slider is quieter in the proportion of the two volumes.
    void image_audio_bar_volume_slider_sets_the_level_that_arrives() {
        plug_in_image_with_audio({}, {tone_file});
        listen();
        choose({QString::fromLatin1(tone_file)});
        QTRY_VERIFY(preview_bar()->isEnabled());
        auto* volume = preview_bar()->findChild<QSlider*>(u"previewVolume"_s);
        QVERIFY(volume);
        const auto restore_volume = clear_settings({u"audio/volume"_s});
        constexpr int loud = 100;
        constexpr int quiet = 60;
        volume->setValue(loud);
        auto* play = preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s);
        QVERIFY(play);
        play->click();
        QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PlayingState);
        hear_the_tone();
        // Once the tone has filled the whole stretch that is measured.
        QTest::qWait(listen_milliseconds);
        // The level of the sine at the loud volume is the reference: how the server maps the file's channels to the
        // output's is its own matter.
        const double loud_level = recent_level();
        const auto loud_volume = static_cast<double>(preview_bar()->output_volume());
        volume->setValue(quiet);
        const auto quiet_volume = static_cast<double>(preview_bar()->output_volume());
        QVERIFY(quiet_volume < loud_volume);
        const double wanted = loud_level * quiet_volume / loud_volume;
        const auto level_is_near = [&] { return std::abs(recent_level() - wanted) < level_tolerance * loud_level; };
        // Both of one stretch: a gap in the sound just after the level was right would fail a tone asked for once.
        QTRY_VERIFY2_WITH_TIMEOUT(level_is_near() && tone_is_heard(),
                                  qPrintable(what_was_heard() + u", wanted a level of %1"_s.arg(wanted)), wait_milliseconds);
    }

    // A no-op click on the volume slider while muted must not persist the muted zero as the volume to keep.
    void image_audio_bar_noop_click_while_muted_keeps_the_volume() {
        plug_in_image_with_audio({}, {"song.flac"});
        choose({u"song.flac"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
        auto* volume = preview_bar()->findChild<QSlider*>(u"previewVolume"_s);
        QVERIFY(volume);
        auto* mute = preview_bar()->findChild<QAbstractButton*>(u"previewMute"_s);
        QVERIFY(mute);
        constexpr int volume_steps_of_test = 100;
        constexpr int set_to = 50;
        constexpr float volume_tolerance = 0.001F;
        const auto restore_volume = clear_settings({u"audio/volume"_s});
        volume->setValue(set_to);
        const float wanted = QtAudio::convertVolume(static_cast<float>(set_to) / volume_steps_of_test,
                                                     QtAudio::LogarithmicVolumeScale, QtAudio::LinearVolumeScale);
        QTRY_VERIFY(qAbs(preview_bar()->output_volume() - wanted) < volume_tolerance);
        QCOMPARE(QSettings().value(u"audio/volume"_s).toFloat(), wanted);
        mute->click();
        QTRY_VERIFY(qAbs(preview_bar()->output_volume()) < volume_tolerance);
        // A click on the groove where the handle already is: the value does not change, only sliderReleased fires.
        const int at = QStyle::sliderPositionFromValue(volume->minimum(), volume->maximum(), volume->value(),
                                                       volume->width());
        const QPoint where(at, volume->height() / 2);
        QTest::mousePress(volume, Qt::LeftButton, {}, where);
        QCOMPARE(volume->value(), set_to);
        QTest::mouseRelease(volume, Qt::LeftButton, {}, where);
        // The volume to keep is still the one from before the mute, not the muted zero.
        QCOMPARE(QSettings().value(u"audio/volume"_s).toFloat(), wanted);
    }

    // The rewind button seeks to the start of the file.
    void image_audio_bar_rewind_button_seeks_to_start() {
        plug_in_image_with_audio({}, {"song.flac"});
        choose({u"song.flac"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
        QTRY_VERIFY(preview_bar()->duration() > 0);
        auto* rewind = preview_bar()->findChild<QAbstractButton*>(u"previewRewind"_s);
        QVERIFY(rewind);
        auto* position = preview_bar()->findChild<QSlider*>(u"previewPosition"_s);
        QVERIFY(position);
        preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s)->click();
        QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PlayingState);
        // Seek somewhere into the file first.
        constexpr int quarters = 4;
        constexpr int dragged_to = 3;
        const QPoint middle(position->width() / 2, position->height() / 2);
        const QPoint at(position->width() * dragged_to / quarters, position->height() / 2);
        QTest::mousePress(position, Qt::LeftButton, {}, middle);
        QTest::mouseMove(position, at);
        QTest::mouseRelease(position, Qt::LeftButton, {}, at);
        QTRY_VERIFY(preview_bar()->position() > preview_bar()->duration() / quarters);
        rewind->click();
        QTRY_VERIFY(preview_bar()->position() < preview_bar()->duration() / quarters);
    }

    // Qt takes a tooltip that looks like HTML for that; the label itself is plain text.
    void image_audio_bar_shows_a_title_as_it_is() {
        plug_in_image({"a.mp3"});
        choose({u"a.mp3"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
        const auto* title = preview_bar()->findChild<QLabel*>(u"previewTitle"_s);
        QVERIFY(title);
        QCOMPARE(title->toolTip(), u"a.mp3"_s);
        const QString named = u"Song <i>live</i>"_s;
        // Another title for the same file, and one for another file.
        for (const char* file : {"/a.mp3", "/b.mp3"}) {
            preview_bar()->preview(m_root.toStdString() + file, named);
            QCOMPARE(title->text(), named);
            QCOMPARE(title->toolTip(), plain_tool_tip(named));
            QVERIFY(title->toolTip().contains(u"&lt;i&gt;live"_s));
        }
    }

    // A file no plugin can decode is said so in the bar, and the button goes back to Play.
    void image_audio_bar_says_when_a_file_cannot_be_played() {
        plug_in_image({"bad.mp3"});
        choose({u"bad.mp3"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
        preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s)->click();
        auto* message = preview_bar()->findChild<QLabel*>(u"previewMessage"_s);
        QVERIFY(message);
        QTRY_VERIFY2(message->isVisible() && !message->text().isEmpty(), qPrintable(message->text()));
        // The state change that sets the button back can arrive after the error.
        QTRY_COMPARE(preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s)->accessibleName(), u"Play"_s);
    }

    // A file whose reading hangs from its opening on (a FIFO nobody writes to): the window goes on through every choice
    // and the eject, which itself waits until the file is closed.
    void image_audio_bar_a_file_that_does_not_open_holds_up_nothing() {
        plug_in_image_with_audio({}, {"song.flac"});
        choose({u"song.flac"_s});
        QTRY_VERIFY(preview_bar()->duration() > 0);
        HangingFile hanging(m_files.filePath(u"hanging.mp3"_s).toStdString());
        preview_bar()->preview(hanging.path(), u"hanging"_s);
        QTest::qWait(short_wait_milliseconds);
        preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s)->click();
        preview_bar()->preview(m_root.toStdString() + "/song.flac", u"song"_s);
        press(u"Eject"_s);
        QVERIFY(!preview_bar()->isEnabled());
        QTest::qWait(short_wait_milliseconds);
        QVERIFY(!hanging.is_let_go());
        QVERIFY(m_drives->ejects.isEmpty());
        hanging.let_go();
        QTRY_COMPARE(m_drives->ejects, QStringList{m_root});
    }

    // A read that hangs while the file is loaded, or in the middle of its playing, holds up no control and no choice.
    void image_audio_bar_a_read_that_hangs_holds_up_nothing_data() {
        QTest::addColumn<bool>("playing");
        QTest::addColumn<QString>("then");
        for (const bool playing : {false, true}) {
            for (const QString& then : {u"play"_s, u"rewind"_s, u"seek"_s, u"another"_s, u"none"_s, u"write"_s,
                                        u"rewind twice"_s, u"another twice"_s, u"play and lose the focus"_s}) {
                QTest::newRow(qPrintable((playing ? u"playing, then "_s : u"loading, then "_s) + then)) << playing << then;
            }
        }
    }

    void image_audio_bar_a_read_that_hangs_holds_up_nothing() {
        QFETCH(const bool, playing);
        QFETCH(const QString, then);
        plug_in_image_with_audio({"b", "a"}, {tone_file, "song.flac"});
        const QString before_write = on_image::listed(m_root.toStdString());
        auto* play = preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s);
        auto* position = preview_bar()->findChild<QSlider*>(u"previewPosition"_s);
        const auto seek_to_quarter = [position](int quarter) {
            constexpr int quarters = 4;
            const QPoint at(position->width() * quarter / quarters, position->height() / 2);
            QTest::mouseClick(position, Qt::LeftButton, {}, at);
        };
        std::optional<PreviewReadGate> gate;
        if (playing) {
            choose({QString::fromLatin1(tone_file)});
            QTRY_VERIFY(preview_bar()->duration() > 0);
            play->click();
            QTRY_VERIFY(preview_bar()->position() > 0);
            gate.emplace();
            // Another place of the file is read anew.
            seek_to_quarter(3);
        } else {
            gate.emplace();
            choose({QString::fromLatin1(tone_file)});
        }
        QTRY_VERIFY(gate->holds());
        auto* rewind = preview_bar()->findChild<QAbstractButton*>(u"previewRewind"_s);
        if (then == u"play"_s) {
            play->click();
        } else if (then == u"rewind"_s) {
            rewind->click();
        } else if (then == u"rewind twice"_s) {
            rewind->click();
            rewind->click();
        } else if (then == u"another twice"_s) {
            choose({u"song.flac"_s});
            choose({QString::fromLatin1(tone_file)});
        } else if (then == u"play and lose the focus"_s) {
            if (!playing) {
                play->click();
            }
            preview_bar()->pause();
        } else if (then == u"seek"_s) {
            seek_to_quarter(1);
        } else if (then == u"another"_s) {
            choose({u"song.flac"_s});
        } else if (then == u"none"_s) {
            choose({u"a"_s});
        } else {
            m_window->model().sort_entries(top_entry, SortKey::name);
            press(u"Write"_s);
        }
        // The player ends its threads through the event loop, so a wait of the window's may come only there.
        QTest::qWait(short_wait_milliseconds);
        QVERIFY(gate->holds());
        if (then == u"write"_s) {
            // Nothing else reads the drive while it is written.
            QVERIFY(is_working());
            QCOMPARE(on_image::listed(m_root.toStdString()), before_write);
        }
        gate->open();
        if (then == u"write"_s) {
            QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
            QCOMPARE(on_image::listed(m_root.toStdString()), u"a b song.flac tone.flac"_s);
        } else if (then == u"none"_s) {
            QVERIFY(!preview_bar()->isEnabled());
            QCOMPARE(preview_bar()->source(), QUrl());
        } else {
            // The bar works on with the file that is chosen: it plays when it did or was told to, not else.
            QTRY_VERIFY(preview_bar()->duration() > 0);
            const bool plays = then != u"play and lose the focus"_s && playing != (then == u"play"_s);
            if (plays) {
                QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PlayingState);
            } else {
                QTest::qWait(short_wait_milliseconds);
                QVERIFY(preview_bar()->playback_state() != QMediaPlayer::PlayingState);
                play->click();
            }
            const qint64 before = preview_bar()->position();
            QTRY_VERIFY(preview_bar()->playback_state() == QMediaPlayer::PlayingState && preview_bar()->position() != before);
        }
    }

    // A column dragged to a width goes back to the automatic one on Reset columns.
    void image_reset_columns_gives_back_the_automatic_widths() {
        const auto restore_header = clear_settings(column_keys());
        plug_in_image({"b", "a"});
        auto* header = view()->header();
        constexpr int dragged_by = 40;
        QTRY_VERIFY(columns_fill_the_list());
        const int automatic = header->sectionSize(DriveModel::name_column);
        header->resizeSection(DriveModel::name_column, automatic + dragged_by);
        QTRY_COMPARE(header->sectionSize(DriveModel::name_column), automatic + dragged_by);
        view()->reset_columns();
        QTRY_COMPARE(header->sectionSize(DriveModel::name_column), automatic);
    }

    // A column dragged to a width keeps its share of the list: a wider window widens it with the rest.
    void image_a_dragged_column_scales_with_the_window() {
        const auto restore_header = clear_settings(column_keys());
        plug_in_image({"b", "a"});
        auto* header = view()->header();
        QTRY_VERIFY(columns_fill_the_list());
        constexpr int dragged_to = 200;
        header->resizeSection(DriveModel::mark_column, dragged_to);
        QTRY_COMPARE(header->sectionSize(DriveModel::mark_column), dragged_to);
        const int width_before = view()->viewport()->width();
        constexpr int wider_by = 300;
        m_window->resize(m_window->width() + wider_by, m_window->height());
        // A couple of pixels' worth of rounding in the viewport's width.
        constexpr int width_rounding = 2;
        QTRY_VERIFY(view()->viewport()->width() >= width_before + wider_by - width_rounding);
        // The dragged column grew by its share of the added width, not stayed at the dragged pixels.
        const auto grown = [&] { return header->sectionSize(DriveModel::mark_column); };
        QTRY_VERIFY(grown() > dragged_to);
        QTRY_VERIFY(std::abs(grown() - dragged_to * view()->viewport()->width() / width_before) <= width_rounding);
    }

    // A column dragged narrower than what it holds stays so, and its texts are cut.
    void image_a_column_dragged_narrow_stays_narrow() {
        const auto restore_header = clear_settings(column_keys());
        m_window = std::make_unique<MainWindow>(*m_drives);
        m_window->show();
        plug_in_image({"b", "a"});
        auto* header = view()->header();
        const auto needed = [this](int column) {
            return std::max(view()->header()->sectionSizeHint(column),
                            static_cast<const QAbstractItemView*>(view())->sizeHintForColumn(column));
        };
        QTRY_COMPARE(header->sectionSize(DriveModel::date_column), needed(DriveModel::date_column));
        const int narrow = std::max(header->minimumSectionSize(), needed(DriveModel::date_column) * 2 / 3);
        QVERIFY(narrow < needed(DriveModel::date_column));
        header->resizeSection(DriveModel::date_column, narrow);
        constexpr int wider_by = 30;
        const int width_before = view()->viewport()->width();
        m_window->resize(m_window->width() + wider_by, m_window->height());
        QTRY_VERIFY(view()->viewport()->width() > width_before);
        QTRY_VERIFY(columns_fill_the_list());
        QCOMPARE(header->sectionSize(DriveModel::date_column),
                 static_cast<int>(std::lround(static_cast<double>(narrow) * view()->viewport()->width() / width_before)));
        // A window made very narrow leaves it a width it can be taken by.
        view()->resize(1, view()->height());
        QTRY_COMPARE(header->sectionSize(DriveModel::date_column), header->minimumSectionSize());
    }

    // A re-read that finds the drive as it was leaves the preview playing, its sound reaching the output; one that finds
    // it changed stops it and the sound; another audio entry takes the one preview there is.
    void image_audio_bar_stops_on_a_changed_reading_and_takes_the_next_audio_entry() {
        plug_in_image_with_audio({"plain"}, {tone_file, "cbr.mp3"});
        listen();
        choose({QString::fromLatin1(tone_file)});
        QTRY_VERIFY(preview_bar()->isEnabled());
        auto* play = preview_bar()->findChild<QAbstractButton*>(u"previewPlay"_s);
        QVERIFY(play);
        play->click();
        QTRY_COMPARE(preview_bar()->playback_state(), QMediaPlayer::PlayingState);
        hear_the_tone();
        const QSignalSpy read_on_demand(m_window.get(), &MainWindow::drive_read_again);
        press_read_again();
        QTRY_COMPARE(read_on_demand.count(), 1);
        QVERIFY(preview_bar()->isEnabled());
        QCOMPARE(preview_bar()->playback_state(), QMediaPlayer::PlayingState);
        hear_the_tone();
        // Another program adds a file meanwhile.
        QFile added(m_root + u"/added"_s);
        QVERIFY(added.open(QIODevice::WriteOnly));
        added.close();
        press_read_again();
        QTRY_VERIFY(!preview_bar()->isEnabled());
        QCOMPARE(preview_bar()->playback_state(), QMediaPlayer::StoppedState);
        hear_nothing();
        choose({u"cbr.mp3"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
        QCOMPARE(preview_bar()->source(), QUrl::fromLocalFile(m_root + u"/cbr.mp3"_s));
        QCOMPARE(preview_bar()->playback_state(), QMediaPlayer::StoppedState);
    }

    // The bar is always there, disabled when no audio is chosen.
    void image_audio_bar_is_always_visible_but_disabled_without_audio() {
        plug_in_image_with_audio({"plain"}, {"song.flac"});
        QVERIFY(preview_bar()->isVisible());
        QVERIFY(!preview_bar()->isEnabled());
        choose({u"song.flac"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
        choose({u"plain"_s});
        QTRY_VERIFY(!preview_bar()->isEnabled());
        QVERIFY(preview_bar()->isVisible());
    }

    // A click in the volume slider's groove sets the volume where clicked, not one step on.
    void image_audio_bar_volume_slider_click_sets_the_value() {
        plug_in_image_with_audio({}, {"song.flac"});
        choose({u"song.flac"_s});
        QTRY_VERIFY(preview_bar()->isEnabled());
        auto* volume = preview_bar()->findChild<QSlider*>(u"previewVolume"_s);
        QVERIFY(volume);
        constexpr int volume_steps_of_test = 100;
        constexpr float volume_tolerance = 0.01F;
        const auto restore_volume = clear_settings({u"audio/volume"_s});
        constexpr int quarters = 4;
        constexpr int clicked_at = 3;
        const QPoint at(volume->width() * clicked_at / quarters, volume->height() / 2);
        QTest::mousePress(volume, Qt::LeftButton, {}, at);
        QTest::mouseRelease(volume, Qt::LeftButton, {}, at);
        const int expected = volume_steps_of_test * clicked_at / quarters;
        // One step off, as the groove is a little narrower than the widget.
        constexpr int slider_step_tolerance = 1;
        QTRY_VERIFY(qAbs(volume->value() - expected) <= slider_step_tolerance);
        const float wanted = QtAudio::convertVolume(static_cast<float>(volume->value()) / volume_steps_of_test,
                                                     QtAudio::LogarithmicVolumeScale, QtAudio::LinearVolumeScale);
        QTRY_VERIFY(qAbs(preview_bar()->output_volume() - wanted) < volume_tolerance);
    }

    // The space text follows the marks: what is free at the end after a drop or a deletion, too large when it is not enough.
    void image_the_space_text_follows_the_marks() {
        // A small free space, so that what a deletion frees shows in the text.
        constexpr qint64 small_free_space = 20LL * 1000 * 1000;
        // A file big enough that deleting it changes what the text says.
        const fs::path big = fs::path(m_root.toStdString()) / "big";
        on_image::make_file(big, 1);
        constexpr qint64 big_file_bytes = 16LL * 1000 * 1000;
        fs::resize_file(big, big_file_bytes);
        plug_in_image({"a"});
        m_drives->drives[0].free_space = free_of(small_free_space);
        m_drives->announce();
        QTRY_VERIFY(space_text().contains(u"free"_s) && !space_text().contains(u"after writing"_s));
        drop({make_source(u"new"_s, "12345")}, 0);
        QTRY_VERIFY(space_text().contains(u"free after writing"_s));
        // A deletion frees room: the text is compared before and after, not looked for as a substring that was
        // already there.
        const QString before_deletion = space_text();
        choose({u"big"_s});
        QTest::keyClick(view(), Qt::Key_Delete);
        QTRY_VERIFY(space_text() != before_deletion);
        QVERIFY(space_text().contains(u"free after writing"_s));
        // More than what is free: said so.
        const QString huge = m_files.filePath(u"from/huge"_s);
        std::ofstream(huge.toStdString()).close();
        constexpr qint64 more_than_free = 13LL * 1000 * 1000 * 1000;
        fs::resize_file(huge.toStdString(), more_than_free);
        drop({huge}, 0);
        QTRY_VERIFY(space_text().contains(u"too large"_s));
    }

    // What an interrupted run left makes room for the new files, which shows once its bytes were compared with the files'. A
    // reading again that finds nothing changed keeps it.
    void image_the_space_text_counts_an_unfinished_copy() {
        constexpr std::uintmax_t unfinished_bytes = 16'000'000;
        constexpr qint64 small_free_space = 20'000'000;
        constexpr std::uintmax_t new_bytes = 30'000'000;
        std::ofstream(fs::path(m_root.toStdString()) / unfinished_copy, std::ios::binary) << std::string(unfinished_bytes, 'u');
        plug_in_image({"a"});
        m_drives->drives[0].free_space = free_of(small_free_space);
        m_drives->announce();
        const QString large = m_files.filePath(u"from/large"_s);
        on_image::make_file(large.toStdString(), new_bytes);
        drop({large}, 0);
        QTRY_VERIFY(space_text().contains(u"free after writing"_s));
        const QString said = space_text();
        const QSignalSpy read_again(m_window.get(), &MainWindow::drive_read_again);
        press_read_again();
        QTRY_COMPARE(read_again.count(), 1);
        QCOMPARE(space_text(), said);
        // Another program takes it away beside another leftover, so that the list stays as it is.
        fs::create_directory(fs::path(m_root.toStdString()) / first_work_folder);
        press_read_again();
        QTRY_COMPARE(read_again.count(), 2);
        fs::remove(fs::path(m_root.toStdString()) / unfinished_copy);
        press_read_again();
        QTRY_COMPARE(read_again.count(), 3);
        QTRY_VERIFY(space_text().contains(u"too large"_s));
    }

    // As the drives library lists a drive: without its free space until the system has told it.
    void image_the_free_space_shows_when_it_comes() {
        on_image::make_file(fs::path(m_root.toStdString()) / "a", 1);
        {
            const QSignalBlocker blocker(m_drives.get());
            m_drives->plug_in(m_root, u"MUSIC"_s);
            m_drives->drives[0].free_space.reset();
        }
        m_drives->announce();
        QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
        QCOMPARE(space_text(), QString());
        QVERIFY(!space_bar()->isVisible());
        constexpr qint64 free_bytes = 5'000'000'000;
        m_drives->drives[0].free_space = free_of(free_bytes);
        m_drives->announce();
        QCOMPARE(space_text(), u"%1 of %2 free"_s.arg(size_text(free_bytes), size_text(m_drives->drives[0].part_size)));
        QVERIFY(space_bar()->isVisible());
    }

    // Choosing another drive with marks asks, and Cancel keeps the first one open with its marks.
    void image_choosing_another_drive_with_marks_asks() {
        plug_in_image({"a"});
        const QString other = m_files.filePath(u"other"_s);
        fs::create_directory(other.toStdString());
        m_drives->plug_in(other, u"OTHER"_s);
        drop({make_source(u"new"_s, "1")}, 0);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        answer_to(u"Open the other stick or card without writing these changes?"_s, u"Cancel"_s);
        choose_drive(other);
        QTRY_VERIFY(m_answers.isEmpty());
        QVERIFY(button(u"Write"_s)->isEnabled());
        QCOMPARE(listed(), u"new a"_s);
        answer(u"Do not write them"_s);
        choose_drive(other);
        QTRY_VERIFY(m_answers.isEmpty());
        QTRY_VERIFY(m_drives->mounts.contains(other));
        QTRY_VERIFY(shows_part(u"not on a USB stick"_s));
    }

    // A dropped file that cannot be read is said so, and left out of the list.
    void image_a_dropped_file_that_cannot_be_read_is_left_out() {
        if (geteuid() == 0) {
            QSKIP("a superuser reads every file");
        }
        plug_in_image({"a"});
        const QString unreadable = make_source(u"unreadable"_s, "1");
        fs::permissions(unreadable.toStdString(), fs::perms::owner_write, fs::perm_options::replace);
        drop({make_source(u"ok"_s, "1"), unreadable}, 0);
        QTRY_VERIFY(shows_part(u"could not be read: unreadable"_s));
        QTRY_COMPARE(listed(), u"ok a"_s);
    }

    // ---- What the window says after a failed write, an eject and a drop ----

    void image_a_second_write_that_failed_is_not_told_as_written_data() {
        QTest::addColumn<bool>("elsewhere");
        QTest::newRow("Eject") << false;
        QTest::newRow("ejected by another program") << true;
    }

    // The fault leaves no marks: the names are as wished as far as the computer can tell, and whether they are on the
    // drive nobody knows. What the first write said does not hold any more.
    void image_a_second_write_that_failed_is_not_told_as_written() {
        QFETCH(const bool, elsewhere);
        plug_in_image({"one"});
        m_window->model().rename(entry(u"one"_s), u"two"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        m_window->model().rename(entry(u"two"_s), u"three"_s);
        fail_a_flush();
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"reported a fault"_s) && button(u"Eject"_s)->isEnabled(), wait_milliseconds);
        QCOMPARE(listed(), u"three"_s);
        QVERIFY(!button(u"Write"_s)->isEnabled());
        if (elsewhere) {
            eject_elsewhere();
            QVERIFY(shows_part(u"MUSIC (32 GB) is ejected. Take it out, or press “Read again” to go on with it."_s));
            QVERIFY(!shows_part(u"What was written to it is on it"_s));
            QVERIFY(!shows_part(u"It was not written to"_s));
        } else {
            // An eject refused first takes nothing back.
            m_drives->eject_error = DriveError::busy;
            press(u"Eject"_s);
            QTRY_VERIFY(shows_part(u"Another program still uses it"_s) && button(u"Eject"_s)->isEnabled());
            QVERIFY(shows_part(u"reported a fault"_s));
            QVERIFY(!shows_part(u"Everything is written"_s));
            m_drives->eject_error.reset();
            press(u"Eject"_s);
            QTRY_VERIFY(shows(u"Safe to unplug"_s));
            QVERIFY(!shows_part(u"is written"_s));
        }
        QVERIFY(shows_part(u"reported a fault"_s));
    }

    void image_an_eject_elsewhere_after_a_write_that_ended_half_way_says_so_data() {
        QTest::addColumn<bool>("stopped");
        QTest::newRow("failed") << false;
        QTest::newRow("stopped") << true;
    }

    void image_an_eject_elsewhere_after_a_write_that_ended_half_way_says_so() {
        QFETCH(const bool, stopped);
        plug_in_image({"a"});
        if (stopped) {
            write_and_stop_on_the_way();
        } else {
            drop_two_of_which_the_second_fails();
            press(u"Write"_s);
            QTRY_VERIFY_WITH_TIMEOUT(button(u"Write"_s)->isEnabled() && shows_part(u"2 could not be read"_s), wait_milliseconds);
            QVERIFY(QFile::exists(m_root + u"/1"_s));
        }
        eject_elsewhere();
        QVERIFY(shows_part(u"is ejected. Take it out, or press “Read again” to go on with it."_s));
        QVERIFY(shows_part(u"Not everything that was marked is written."_s));
        QCOMPARE(shows_part(u"2 could not be read"_s), !stopped);
        QVERIFY(!shows_part(u"changes were not written"_s));
        // The marks that are left are still there.
        press(u"Read again"_s);
        QTRY_VERIFY(button(u"Write"_s)->isEnabled());
        QCOMPARE(listed(), u"1 2 a"_s);
    }

    void image_a_failed_write_is_told_no_more_once_its_file_is_taken_out_data() {
        QTest::addColumn<bool>("elsewhere");
        QTest::newRow("Eject") << false;
        QTest::newRow("ejected by another program") << true;
    }

    // What is left of the list is on the drive: there is nothing to try again.
    void image_a_failed_write_is_told_no_more_once_its_file_is_taken_out() {
        QFETCH(const bool, elsewhere);
        plug_in_image({"a"});
        // The kernel says that it is empty, and gives it a text once it is read.
        const QString second = m_files.filePath(u"from/2"_s);
        fs::create_symlink("/proc/self/status", second.toStdString());
        drop({make_source(u"1"_s, "x"), second}, 1);
        QTRY_COMPARE(listed(), u"a 1 2"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(button(u"Write"_s)->isEnabled() && shows_part(u"2 could not be read"_s), wait_milliseconds);
        choose({u"2"_s});
        QTest::keyClick(view(), Qt::Key_Delete);
        QCOMPARE(listed(), u"a 1"_s);
        QVERIFY(!button(u"Write"_s)->isEnabled());
        if (elsewhere) {
            eject_elsewhere();
            QVERIFY(shows_part(u"What was written to it is on it."_s));
        } else {
            press(u"Eject"_s);
            QTRY_VERIFY(shows(u"Safe to unplug"_s));
        }
        QVERIFY(!shows_part(u"could not be read"_s));
        QVERIFY(!shows_part(u"Not everything that was marked"_s));
    }

    void image_marks_dropped_after_a_write_that_ended_half_way_are_told_as_not_all_written() {
        plug_in_image({"a"});
        drop_two_of_which_the_second_fails();
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(button(u"Write"_s)->isEnabled() && shows_part(u"2 could not be read"_s), wait_milliseconds);
        warn_of_the_drive();
        QTRY_VERIFY(shows_part(u"Not everything that was marked is written."_s));
        QVERIFY(!shows_part(u"The marked changes were not written."_s));
        // The user gave up nothing: it is said to the end.
        QTRY_VERIFY(button(u"Eject"_s)->isEnabled());
        press(u"Eject"_s);
        QTRY_VERIFY(shows(u"Safe to unplug"_s));
        QVERIFY(shows_part(u"2 could not be read"_s));
    }

    // The write left something of its own on the drive, which the next one finishes.
    void image_a_failed_write_is_told_as_long_as_it_is_unfinished() {
        plug_in_image({"a"});
        drop_two_of_which_the_second_fails();
        const ActionAtNotice leaver(m_window.get(), u"2 could not be read"_s, [this] {
            fs::create_directory(fs::path(m_root.toStdString()) / "TIDYSTK1");
        });
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(button(u"Write"_s)->isEnabled() && shows_part(u"2 could not be read"_s), wait_milliseconds);
        choose({u"2"_s});
        QTest::keyClick(view(), Qt::Key_Delete);
        m_window->model().move({entry(u"1"_s)}, top_entry, -1);
        QVERIFY(!m_window->model().arrangement().differs_from_drive());
        QVERIFY(button(u"Write"_s)->isEnabled());
        press(u"Eject"_s);
        QTRY_VERIFY(shows(u"Safe to unplug"_s));
        QVERIFY(shows_part(u"2 could not be read"_s));
    }

    // Another medium may come under the id of the one that was pulled out.
    void image_what_was_written_is_not_said_of_the_drive_that_comes_after() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        m_drives->eject_error = DriveError::gone;
        press(u"Eject"_s);
        QTRY_VERIFY(shows(u"Not ejected"_s));
        m_drives->plug_in(m_root, u"MUSIC"_s);
        QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
        eject_elsewhere();
        QVERIFY(shows_part(u"It was not written to."_s));
    }

    void image_files_not_added_are_told_when_the_drive_does_not_open_again() {
        plug_in_image({"a"});
        drop({make_source(u"new"_s, "1")}, 0);
        m_drives->mount_error = DriveError::busy;
        warn_of_the_drive();
        QTRY_VERIFY(shows(u"MUSIC (32 GB) could not be opened"_s));
        QVERIFY(shows_part(u"The files were not added to the list."_s));
    }

    // Refused as another program uses it, and ejected by that program then, a file manager say.
    void image_an_eject_elsewhere_after_a_refused_eject_says_what_is_on_it() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"is written"_s), wait_milliseconds);
        m_drives->eject_error = DriveError::busy;
        press(u"Eject"_s);
        QTRY_VERIFY(shows_part(u"Everything is written. Another program still uses it"_s) && button(u"Eject"_s)->isEnabled());
        press(u"Eject"_s);
        QTRY_VERIFY(shows_part(u"Everything is written. Another program still uses it"_s) && button(u"Eject"_s)->isEnabled());
        eject_elsewhere();
        QVERIFY(shows_part(u"What was written to it is on it."_s));
    }

    void image_a_window_closed_as_the_write_finishes_stays_when_it_cannot_be_read_back_data() {
        QTest::addColumn<bool>("pulled_out");
        QTest::newRow("drive there") << false;
        QTest::newRow("pulled out") << true;
    }

    // The fault of a drive that is still there is told; one that is gone needs no window any more.
    void image_a_window_closed_as_the_write_finishes_stays_when_it_cannot_be_read_back() {
        QFETCH(const bool, pulled_out);
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        if (pulled_out) {
            m_drives->on_refresh = [this] { m_drives->pull_out(m_root); };
        }
        const auto real_answers = qScopeGuard([] { answer_to_lstat() = {}; });
        const ActionAtDisabling closer(button(u"Stop"_s), [this] { QVERIFY(!m_window->close()); });
        // Greyed again as the reading back starts.
        const ActionAtDisabling failing(
            button(u"Stop"_s), [] { answer_to_lstat() = [](const fs::path&) { return EIO; }; }, 2);
        press(u"Write"_s);
        if (pulled_out) {
            QTRY_VERIFY_WITH_TIMEOUT(!m_window->isVisible(), wait_milliseconds);
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(!is_working() || !m_window->isVisible(), wait_milliseconds);
            QTest::qWait(short_wait_milliseconds);
            QVERIFY(m_window->isVisible());
            QVERIFY(shows(u"MUSIC (32 GB) could not be read again"_s));
            QVERIFY(shows_part(u"reported a fault"_s));
        }
        QVERIFY(m_drives->ejects.isEmpty());
    }

    // An unreadable file and a link to a folder in one dropped folder, beside a file of the drive and a web address: every
    // reason is told.
    void image_every_reason_why_something_dropped_is_left_out_is_told() {
        if (geteuid() == 0) {
            QSKIP("a superuser reads every file");
        }
        plug_in_image({"a"});
        const QString pack = m_files.filePath(u"from/pack"_s);
        fs::create_directory(pack.toStdString());
        make_source(u"pack/inside"_s, "1");
        fs::permissions(make_source(u"pack/unreadable"_s, "1").toStdString(), fs::perms::owner_write, fs::perm_options::replace);
        fs::create_symlink(m_files.filePath(u"from"_s).toStdString(), (pack + u"/to-from"_s).toStdString());
        m_window->model().dropMimeData(
            urls({QUrl(u"https://example.org/x"_s), QUrl::fromLocalFile(m_root + u"/a"_s), QUrl::fromLocalFile(pack)}).get(),
            Qt::CopyAction, 0, 0, {});
        QTRY_COMPARE(listed(), u"pack(inside) a"_s);
        QVERIFY(shows_part(u"not on this computer"_s));
        QVERIFY(shows_part(u"are on this stick or card already"_s));
        QVERIFY(shows_part(u"could not be read: unreadable"_s));
        QVERIFY(shows_part(u"links to a folder: to-from"_s));
        // They are of this drop alone: the next one starts anew.
        drop({make_source(u"b"_s, "1"), m_root + u"/a"_s}, 0);
        QTRY_COMPARE(listed(), u"b pack(inside) a"_s);
        QVERIFY(shows_part(u"are on this stick or card already"_s));
        QVERIFY(!shows_part(u"not on this computer"_s));
        QVERIFY(!shows_part(u"could not be read"_s));
    }

    // UDisks restarts while a stick without marks opens: the call that was cut off is made again, once.
    void image_an_opening_without_marks_cut_off_by_udisks_is_tried_again() {
        m_drives->answers_mounts = false;
        plug_in_image({"b", "a"}, false);
        QCOMPARE(m_drives->mounts, QStringList{m_root});
        start_udisks(stop_udisks());
        QVERIFY(shows_part(u"Opening MUSIC"_s));
        emit m_drives->mount_failed(m_root, DriveError::no_service);
        QVERIFY(!shows_part(u"could not be opened"_s));
        QCOMPARE(m_drives->mounts, (QStringList{m_root, m_root}));
        m_drives->answer_mount(m_root);
        QTRY_COMPARE(listed(), u"b a"_s);
    }

    void image_files_looked_at_while_the_drive_changes_are_told_as_not_added_data() {
        QTest::addColumn<QString>("change");
        QTest::addColumn<bool>("marks");
        QTest::newRow("ejected") << u"ejected"_s << false;
        QTest::newRow("ejected with marks") << u"ejected"_s << true;
        QTest::newRow("another state") << u"state"_s << false;
        QTest::newRow("another state with marks") << u"state"_s << true;
        QTest::newRow("locked") << u"locked"_s << false;
        QTest::newRow("UDisks away") << u"udisks"_s << false;
        QTest::newRow("UDisks away with marks") << u"udisks"_s << true;
    }

    void image_files_looked_at_while_the_drive_changes_are_told_as_not_added() {
        QFETCH(const QString, change);
        QFETCH(const bool, marks);
        const QString on_the_page = u"The files were not added to the list."_s;
        const QString beside_the_list = u"so nothing was added. Add the files again."_s;
        plug_in_image({"b", "a"});
        if (marks) {
            m_window->model().sort_entries(top_entry, SortKey::name);
        }
        QString told;
        if (change == u"udisks"_s && !marks) {
            m_before_answer = [&told] { told = question_text(); };
            answer(u"OK"_s);
        }
        drop({make_source(u"new"_s, "1")}, 0);
        QList<Drive> drives;
        if (change == u"ejected"_s) {
            eject_elsewhere();
        } else if (change == u"state"_s) {
            warn_of_the_drive();
        } else if (change == u"locked"_s) {
            m_drives->drives[0].state = DriveState::locked;
            m_drives->drives[0].reason = DriveReason::mounted_read_only;
            m_drives->announce();
        } else {
            drives = stop_udisks();
        }
        QTRY_VERIFY(!is_working() && m_answers.isEmpty());
        if (change == u"udisks"_s && !marks) {
            QCOMPARE(told, on_the_page);
            return;
        }
        if (change != u"state"_s) {
            QVERIFY(shows_part(on_the_page));
        }
        if (change == u"locked"_s) {
            return;
        }
        // Said once more when the list is back.
        if (change == u"ejected"_s) {
            press(u"Read again"_s);
        } else if (change == u"udisks"_s) {
            start_udisks(drives);
        }
        QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
        QVERIFY(shows_part(beside_the_list));
        const bool marks_go = change == u"state"_s;
        QCOMPARE(listed(), marks && !marks_go ? u"a b"_s : u"b a"_s);
        QCOMPARE(shows_part(u"The marked changes were not written."_s), marks && marks_go);
    }

    // That the list was read again is said beside the list alone, and not after the drive was ejected.
    void image_files_not_added_are_told_beside_the_list_alone() {
        m_drives->eject_removes = false;
        plug_in_image({"a"});
        drop({make_source(u"new"_s, "1")}, 0);
        eject_elsewhere();
        QTRY_VERIFY(shows_part(u"The files were not added to the list."_s));
        m_drives->mount_error = DriveError::busy;
        press(u"Read again"_s);
        QTRY_VERIFY(shows(u"MUSIC (32 GB) could not be opened"_s));
        QVERIFY(!shows_part(u"so nothing was added"_s));
        m_drives->mount_error.reset();
        press(u"Eject"_s);
        QTRY_VERIFY(shows(u"Safe to unplug"_s));
        choose_drive(m_root);
        QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
        QVERIFY(!shows_part(u"so nothing was added"_s));
    }

    // A drive that takes the place of the one that was pulled out gets none of its files.
    void image_files_looked_at_for_a_drive_pulled_out_go_to_no_other() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        const Drive other = [this] {
            Drive drive = m_drives->drives[0];
            drive.id = m_files.filePath(u"other"_s);
            return drive;
        }();
        fs::remove(other.id.toStdString());
        fs::create_symlink(m_root.toStdString(), other.id.toStdString());
        m_before_answer = [this] {
            // The other one is open behind the message.
            QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
        };
        answer(u"OK"_s);
        drop({make_source(u"new"_s, "1")}, 0);
        m_drives->drives = {other};
        m_drives->announce();
        QTRY_VERIFY(m_answers.isEmpty() && !is_working());
        QCOMPARE(listed(), u"b a"_s);
    }

    // Closed while what is on it is counted, and the count ends behind the question: the window closes after the prepare.
    void image_a_window_closed_while_the_drive_is_counted_waits_for_the_prepare() {
        plug_in_image({"b", "a"});
        m_window->model().sort_entries(top_entry, SortKey::name);
        m_drives->answers_prepares = false;
        answer(u"Do not write them"_s);
        press(u"Prepare for player…"_s);
        QVERIFY(m_answers.isEmpty());
        QVERIFY(is_working());
        in_dialog([](const PrepareDialog& dialog) { erase(dialog)->click(); });
        // Answered once the prepare runs. No wait in the answer itself: it would hold up the dialog that opens over the
        // question.
        m_answers.append(u"Do not write them"_s);
        QTimer prepare_runs;
        connect(&prepare_runs, &QTimer::timeout, this, [this, &prepare_runs] {
            if (!m_drives->prepares.isEmpty()) {
                prepare_runs.stop();
                give_answer(retry_limit);
            }
        });
        prepare_runs.start(retry_milliseconds);
        QVERIFY(!m_window->close());
        QVERIFY(m_answers.isEmpty());
        QVERIFY(m_window->isVisible());
        QVERIFY(shows_part(u"Do not unplug it yet"_s));
        emit m_drives->prepared(m_root);
        QTRY_VERIFY(!m_window->isVisible());
    }

    void image_a_command_leaves_what_the_notice_says_of_the_last_write_data() {
        QTest::addColumn<QString>("command");
        QTest::newRow("empty the trash") << u"Empty the &trash"_s;
        QTest::newRow("numbers") << u"Put &numbers before the names"_s;
        QTest::newRow("convert") << u"To &MP3"_s;
    }

    void image_a_command_leaves_what_the_notice_says_of_the_last_write() {
        QFETCH(const QString, command);
        const fs::path root = m_root.toStdString();
        // As a desktop makes it: one that finds a trash without these two folders adds them, also amid a write, which then
        // rightly tells of another program.
        fs::create_directories(root / ".Trash-1000" / "info");
        fs::create_directory(root / ".Trash-1000" / "files");
        on_image::make_file(root / ".Trash-1000" / "files" / "t", 1);
        if (!can_convert()) {
            QSKIP("ffmpeg is not installed");
        }
        plug_in_image_with_audio({"a"}, {"song.flac"});
        drop({make_source(u"bad.wav"_s, "no song")}, 0);
        QTRY_VERIFY(entry(u"bad.wav"_s) != no_entry);
        choose({u"bad.wav"_s});
        action(u"To &MP3"_s)->trigger();
        answer(u"Write"_s);
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(shows_part(u"so they were left out: bad.wav"_s) && !is_working(), wait_milliseconds);
        QVERIFY(shows_part(u"still take up"_s));
        choose({u"song.flac"_s});
        action(command)->trigger();
        QVERIFY(button(u"Write"_s)->isEnabled());
        QVERIFY(shows_part(u"is written, in the order of your list"_s));
        QVERIFY(shows_part(u"so they were left out: bad.wav"_s));
        QCOMPARE(shows_part(u"still take up"_s), command != u"Empty the &trash"_s);
    }

    // The notice of a command goes once the command has gone through, and what it stood in the place of comes back.
    void image_a_command_that_goes_through_takes_its_own_notice_out() {
        plug_in_image({"DCIM/", "DCIM/a", "b"});
        QTRY_VERIFY(shows_part(u"camera's card"_s));
        action(u"Take the numbers &off"_s)->trigger();
        QVERIFY(shows_part(u"No numbers put here"_s));
        QVERIFY(!shows_part(u"camera's card"_s));
        action(u"Put &numbers before the names"_s)->trigger();
        QCOMPARE(listed(), u"01 DCIM(01 a) 02 b"_s);
        QVERIFY(!shows_part(u"No numbers put here"_s));
        QVERIFY(shows_part(u"camera's card"_s));
    }

    // The list is read again behind the question, with another file on the drive: the yes was to the old list.
    void image_a_yes_to_a_write_of_a_list_read_again_meanwhile_is_answered() {
        plug_in_image({"b", "a"});
        choose({u"a"_s});
        QTest::keyClick(view(), Qt::Key_Delete);
        on_image::make_file(fs::path(m_root.toStdString()) / "later", 1);
        m_before_answer = [this] {
            remount_elsewhere();
            QTRY_COMPARE(listed(), u"b a later"_s);
        };
        answer(u"Delete and write"_s);
        press(u"Write"_s);
        QVERIFY(!is_working());
        QVERIFY(shows_part(u"so nothing was written. Look it over before you press “Write” again."_s));
        QCOMPARE(on_image::listed(m_root.toStdString()), u"b a later"_s);
        QVERIFY(button(u"Write"_s)->isEnabled());
    }

    void image_files_chosen_for_a_list_read_again_meanwhile_are_told_as_not_added_data() {
        QTest::addColumn<bool>("folder");
        QTest::newRow("files") << false;
        QTest::newRow("folder") << true;
    }

    void image_files_chosen_for_a_list_read_again_meanwhile_are_told_as_not_added() {
        QFETCH(const bool, folder);
        plug_in_image({"a"});
        const QString source = folder ? from() + u"/pack"_s : make_source(u"new"_s, "1");
        if (folder) {
            fs::create_directory(source.toStdString());
        }
        on_image::make_file(fs::path(m_root.toStdString()) / "later", 1);
        m_file_steps.append([this, source](QFileDialog& dialog) {
            remount_elsewhere();
            QTRY_COMPARE(listed(), u"a later"_s);
            // Typed: a dialog that has been open for a while chooses nothing by selectFile().
            dialog.findChild<QLineEdit*>()->setText(source);
            static_cast<QDialog&>(dialog).accept();
        });
        retry_step(&WindowTest::do_file_step, 0, retry_limit);
        action(folder ? u"Add f&older…"_s : u"Add &files…"_s)->trigger();
        QVERIFY(m_file_steps.isEmpty());
        QVERIFY(!is_working());
        QVERIFY(shows_part(u"so nothing was added. Add the files again."_s));
        QCOMPARE(listed(), u"a later"_s);
        // Added now, it is out of date.
        drop({make_source(u"new"_s, "1")}, 0);
        QTRY_COMPARE(listed(), u"new a later"_s);
        QVERIFY(!shows_part(u"so nothing was added"_s));
    }

    // No FAT drive holds such a name; one made by hand and the computer do.
    void image_names_that_look_like_html_are_shown_as_they_are() {
        plug_in_image({"a", "live/"});
        DriveContents contents = m_window->model().arrangement().seen();
        for (DriveEntry& one : contents.entries) {
            if (one.name == "live") {
                one.name = "<i>live";
            }
        }
        m_window->model().set_arrangement(Arrangement(contents));
        choose({u"<i>live"_s});
        const auto actions = m_window->findChildren<QAction*>();
        const auto sort = std::ranges::find_if(actions, [](const QAction* one) { return one->toolTip().contains(u"live"_s); });
        QVERIFY(sort != actions.end());
        QTextDocument shown;
        shown.setHtml((*sort)->toolTip());
        QCOMPARE(shown.toPlainText(), u"Sort “<i>live”"_s);
        QVERIFY(Qt::mightBeRichText((*sort)->toolTip()));
        // The name of the drive in a message, as the others.
        m_drives->drives[0].label = u"<i>MUSIC"_s;
        m_drives->announce();
        m_window->model().sort_entries(top_entry, SortKey::name);
        m_window->model().delete_entries({entry(u"a"_s)});
        auto format = Qt::AutoText;
        QString told;
        m_before_answer = [&format, &told] {
            if (const auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                format = box->textFormat();
            }
            told = question_text();
        };
        answer(u"OK"_s);
        m_drives->pull_out(m_root);
        QTRY_VERIFY(m_answers.isEmpty());
        QVERIFY2(told.startsWith(u"<i>MUSIC (32 GB) was taken out"_s), qPrintable(told));
        QCOMPARE(format, Qt::PlainText);
    }

private:
    [[nodiscard]] AudioPreviewBar* preview_bar() const {
        return m_window->findChild<AudioPreviewBar*>(u"audioPreview"_s);
    }

    [[nodiscard]] QLabel* preview_title() const {
        return preview_bar()->findChild<QLabel*>(u"previewTitle"_s);
    }

    // A new file marked to be converted that is no audio file; false where there is no ffmpeg, the test skipped.
    bool mark_a_bad_song() {
        if (!can_convert()) {
            QTest::qSkip("ffmpeg is not installed", __FILE__, __LINE__);
            return false;
        }
        plug_in_image({"a"});
        drop({make_source(u"bad.wav"_s, "no song")}, 1);
        [this] { QTRY_COMPARE(listed(), u"a bad.wav"_s); }();
        choose({u"bad.wav"_s});
        action(u"To &MP3"_s)->trigger();
        return true;
    }

    // New files "1" and "2" at the top; the second one fails while it is copied, after the first is whole: the kernel says
    // that it is empty, and gives it a text once it is read.
    void drop_two_of_which_the_second_fails() {
        const QString second = m_files.filePath(u"from/2"_s);
        fs::create_symlink("/proc/self/status", second.toStdString());
        drop({make_source(u"1"_s, "x"), second}, 0);
        QTRY_COMPARE(listed(), u"1 2 a"_s);
    }

    // Presses Write; its first flush of the drive answers that the drive has failed.
    void fail_a_flush() {
        fails_a_flush() = true;
        press(u"Write"_s);
        QTRY_VERIFY_WITH_TIMEOUT(!is_working(), wait_milliseconds);
        QVERIFY(!fails_a_flush());
    }

    // New files "1" and "2" at the top of a drive with "a"; the write is stopped while it copies them.
    void write_and_stop_on_the_way() {
        // As large as two of them fit on the image, so that the progress is told while they are copied.
        constexpr std::size_t large = std::size_t{20} << 20U;
        drop({make_source(u"1"_s, std::string(large, 'x')), make_source(u"2"_s, std::string(large, 'y'))}, 0);
        QTRY_COMPARE(listed(), u"1 2 a"_s);
        auto* bar = m_window->findChild<QProgressBar*>(u"progress"_s);
        const auto stop = connect(bar, &QProgressBar::valueChanged, this, [this](int value) {
            if (value > 0) {
                button(u"Stop"_s)->click();
            }
        });
        press(u"Write"_s);
        QTRY_VERIFY2_WITH_TIMEOUT(shows_part(u"Stopped. What was written"_s) && !is_working(), qPrintable(notice_text()), wait_milliseconds);
        disconnect(stop);
    }

    // The work on the drive with "a", which a close waited for, has failed.
    void stays_open_and_asks_about_marks() {
        QVERIFY(m_window->isVisible());
        QTRY_COMPARE(listed(), u"a"_s);
        choose({u"a"_s});
        action(u"De&lete"_s)->trigger();
        QVERIFY(button(u"Write"_s)->isEnabled());
        answer(u"Cancel"_s);
        QVERIFY(!m_window->close());
        QVERIFY(m_answers.isEmpty());
    }

    // What the window's labels say, for a failed check.
    [[nodiscard]] QString notice_text() const {
        QStringList texts;
        for (const QLabel* label : m_window->findChildren<QLabel*>()) {
            if (label->isVisible() && !label->text().isEmpty()) {
                texts.append(label->text());
            }
        }
        return texts.join(u" | "_s);
    }

    // Another program ejects the drive, which stays listed.
    void eject_elsewhere() {
        m_drives->drives[0].mount_point.clear();
        m_drives->announce();
    }

    // The drive is marked as one that starts a computer from now on, which opens it anew.
    void warn_of_the_drive() {
        m_drives->drives[0].state = DriveState::warned;
        m_drives->drives[0].reason = DriveReason::active_partition;
        m_drives->announce();
    }

    // What the message box on view says.
    static QString question_text() {
        const auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        return box == nullptr ? QString() : box->text();
    }

    // What it asks below that.
    static QString question_details() {
        const auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        return box == nullptr ? QString() : box->informativeText();
    }

    // The drive is mounted at another folder, in one change.
    void remount_elsewhere() {
        const QString elsewhere = m_files.filePath(u"elsewhere"_s);
        // Left by an earlier run of the test in this process.
        fs::remove(elsewhere.toStdString());
        fs::create_symlink(m_root.toStdString(), elsewhere.toStdString());
        m_drives->drives[0].mount_point = elsewhere;
        m_drives->announce();
    }

    // The drive keeps its id, and the kernel's number for its medium rises, its mount, if any, from before; another medium
    // has its own volume id.
    void count_anew(bool another) {
        Drive& drive = m_drives->drives[0];
        drive.old_mount = !drive.mount_point.isEmpty();
        drive.mount_point.clear();
        drive.disk_sequence = drive.disk_sequence.value_or(0) + 1;
        if (another) {
            drive.volume_id = u"5678-ABCD"_s;
        }
        m_drives->announce();
    }

    // UDisks goes away, and with it the list of the drives; what it was.
    QList<Drive> stop_udisks() {
        m_drives->service_state = DriveService::missing;
        const QList<Drive> drives = std::exchange(m_drives->drives, {});
        m_drives->announce();
        return drives;
    }

    void start_udisks(const QList<Drive>& drives) {
        m_drives->service_state = DriveService::ready;
        m_drives->drives = drives;
        m_drives->announce();
    }

    // The image with these files and folders, and these audio files of the tests' copied in beside them.
    void plug_in_image_with_audio(const std::vector<std::string>& paths, const std::vector<std::string>& audio_files) {
        for (const std::string& name : audio_files) {
            const fs::path audio = fs::path(TIDYSTICK_TESTS) / "audio" / name;
            fs::copy_file(audio, fs::path(m_root.toStdString()) / name, fs::copy_options::overwrite_existing);
        }
        plug_in_image(paths);
    }

    // Starts recording what reaches the test's own silent output (tests/silent_audio.py).
    void listen() {
        m_sound = std::make_unique<SoundMonitor>();
        QVERIFY2(m_sound->problem().isEmpty(), qPrintable(m_sound->problem()));
        // The recorder delivers silence while nothing plays, so frames arriving show that it runs.
        QTRY_VERIFY_WITH_TIMEOUT(m_sound->mark() > 0, wait_milliseconds);
    }

    [[nodiscard]] static qint64 frames_of(int milliseconds) {
        return qint64{tests::recorded_rate} * milliseconds / tests::milliseconds_per_second;
    }

    // The first frame of the last listen_milliseconds.
    [[nodiscard]] qint64 recent_mark() const { return std::max<qint64>(0, m_sound->mark() - frames_of(listen_milliseconds)); }

    // The level of the last listen_milliseconds, and what it holds of the tone.
    [[nodiscard]] double recent_level() const { return m_sound->level_since(recent_mark()); }

    [[nodiscard]] bool tone_is_heard() const {
        return recent_level() > audible_level && m_sound->tone_share_since(recent_mark(), tone_hertz) > least_tone_share;
    }

    [[nodiscard]] QString what_was_heard() const {
        return u"level %1, share of the tone %2"_s.arg(recent_level()).arg(m_sound->tone_share_since(recent_mark(), tone_hertz));
    }

    // The file's sine arrives within the wait; the player starts a moment after Play.
    void hear_the_tone() { QTRY_VERIFY2_WITH_TIMEOUT(tone_is_heard(), qPrintable(what_was_heard()), wait_milliseconds); }

    // Nothing arrives for a while, once what was on its way has gone by. The recorder delivers silence while nothing
    // plays, so frames must arrive in the stretch, or a stalled recorder would pass for silence.
    void hear_nothing() {
        QTRY_VERIFY2_WITH_TIMEOUT(recent_level() < silent_level, qPrintable(what_was_heard()), wait_milliseconds);
        QTest::qWait(settle_milliseconds);
        const qint64 from = m_sound->mark();
        QTest::qWait(listen_milliseconds);
        QVERIFY2(m_sound->mark() - from >= frames_of(listen_milliseconds) / 2, "the recorder delivers no frames");
        QVERIFY2(m_sound->level_since(from) < silent_level, qPrintable(u"level %1"_s.arg(m_sound->level_since(from))));
    }

    // The message page's picture.
    [[nodiscard]] bool shows_picture() const {
        const auto* icon = m_window->findChild<QLabel*>(u"messageIcon"_s);
        return icon != nullptr && !icon->pixmap().isNull();
    }

    [[nodiscard]] bool shows(const QString& text) const {
        const auto labels = m_window->findChildren<QLabel*>();
        return std::ranges::any_of(labels, [&text](const QLabel* label) { return label->isVisible() && label->text() == text; });
    }

    // The space line beside the list: the label next to the bar that carries the "Space in use" name.
    [[nodiscard]] QString space_text() const {
        const auto labels = space_bar()->parentWidget()->findChildren<QLabel*>();
        return labels.isEmpty() ? QString() : labels.first()->text();
    }

    [[nodiscard]] QProgressBar* space_bar() const {
        const auto bars = m_window->findChildren<QProgressBar*>();
        const auto found = std::ranges::find(bars, u"Space in use"_s, &QProgressBar::accessibleName);
        if (found == bars.end()) {
            QTest::qFail("no bar of the space in use", __FILE__, __LINE__);
            QTest::Internal::throwOnFail();
        }
        return *found;
    }

    [[nodiscard]] bool shows_part(const QString& text) const {
        const auto labels = m_window->findChildren<QLabel*>();
        return std::ranges::any_of(labels, [&text](const QLabel* label) {
            return label->isVisible() && label->text().contains(text);
        });
    }

    [[nodiscard]] QAbstractButton* button(const QString& text) const {
        const auto buttons = m_window->findChildren<QAbstractButton*>();
        const auto found = std::ranges::find_if(buttons, [&text](const QAbstractButton* one) {
            return one->text().remove(u'&') == text;
        });
        if (found == buttons.end()) {
            QTest::qFail(qPrintable(u"no such button: %1"_s.arg(text)), __FILE__, __LINE__);
            QTest::Internal::throwOnFail();
        }
        return *found;
    }

    void press(const QString& text) { QTest::mouseClick(button(text), Qt::LeftButton); }

    [[nodiscard]] DriveView* view() const { return m_window->findChild<DriveView*>(); }

    // The shown columns together are as wide as the list: their widths are set.
    [[nodiscard]] bool columns_fill_the_list() const {
        int sum = 0;
        for (int column = 0; column < DriveModel::column_count; ++column) {
            sum += view()->isColumnHidden(column) ? 0 : view()->header()->sectionSize(column);
        }
        return sum == view()->viewport()->width();
    }

    // The list's columns from left to right.
    [[nodiscard]] std::vector<int> visual_order() const {
        std::vector<int> order;
        order.reserve(DriveModel::column_count);
        for (int place = 0; place < DriveModel::column_count; ++place) {
            order.push_back(view()->header()->logicalIndex(place));
        }
        return order;
    }

    // The entry of that name in the list, shown or not.
    [[nodiscard]] int entry(const QString& name) const {
        const Arrangement& list = m_window->model().arrangement();
        for (const int number : list.shown_entries()) {
            if (number != top_entry && list.name(number) == name) {
                return number;
            }
        }
        return no_entry;
    }

    void choose(const QStringList& names) {
        QList<int> entries;
        for (const QString& name : names) {
            entries.append(entry(name));
        }
        view()->choose(entries);
    }

    // Presses the button in the next question.
    void answer(const QString& text) {
        m_answers.append(text);
        retry_step(&WindowTest::give_answer, 0, retry_limit);
    }

    // The same, and the next question asks this below its text.
    void answer_to(const QString& question, const QString& text) {
        m_before_answer = [question] { QCOMPARE(question_details(), question); };
        answer(text);
    }

    void give_answer(int tries_left) {
        // The question this answer was for never came, or another call of this chain has given it.
        if (m_answers.isEmpty()) {
            return;
        }
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (box == nullptr) {
            if (tries_left <= 0) {
                m_answers.clear();
                QTest::qFail("the expected question never opened", __FILE__, __LINE__);
                return;
            }
            retry_step(&WindowTest::give_answer, retry_milliseconds, tries_left - 1);
            return;
        }
        if (m_before_answer) {
            std::exchange(m_before_answer, {})();
        }
        if (m_answers.isEmpty()) {
            box->reject();
            QFAIL("a question is open with no answer for it");
        }
        const QString text = m_answers.takeFirst();
        for (QAbstractButton* one : box->buttons()) {
            if (one->text().remove(u'&') == text) {
                one->click();
                return;
            }
        }
        box->reject();
        QFAIL("no such button");
    }

    [[nodiscard]] QAction* action(const QString& text) const {
        const auto actions = m_window->findChildren<QAction*>();
        const auto found = std::ranges::find(actions, text, &QAction::text);
        if (found == actions.end()) {
            QTest::qFail(qPrintable(u"no such action: %1"_s.arg(text)), __FILE__, __LINE__);
            QTest::Internal::throwOnFail();
        }
        return *found;
    }

    [[nodiscard]] QAction* show_disks() const { return action(u"Show e&xternal hard disks"_s); }
    [[nodiscard]] QAction* prepare_action() const { return action(u"&Prepare for player…"_s); }
    [[nodiscard]] QAction* rename_drive_action() const { return action(u"Re&name drive…"_s); }
    [[nodiscard]] QAction* info_action() const { return action(u"&Details of the stick or card…"_s); }
    [[nodiscard]] QWidget* info_button() const {
        for (auto* one : m_window->findChildren<QToolButton*>()) {
            if (one->defaultAction() == info_action()) {
                return one;
            }
        }
        return nullptr;
    }
    [[nodiscard]] bool is_working() const { return button(u"Stop"_s)->isVisible(); }
    void press_read_again() const { action(u"&Read again"_s)->trigger(); }

    // The buttons of the page that says why there is no list.
    [[nodiscard]] QStringList message_buttons() const {
        QStringList texts;
        for (const auto* one : m_window->findChildren<QToolButton*>()) {
            if (one->isVisible() && one->parentWidget()->objectName() == u"message"_s) {
                texts.append(one->text().remove(u'&'));
            }
        }
        return texts;
    }

    // ---- "Prepare for player" ----

    [[nodiscard]] QString from() const { return m_files.filePath(u"from"_s); }

    // The folder of the sources stands for the drive.
    void plug_in_locked(DriveReason reason, const std::function<void(Drive&)>& change = {}) {
        if (change) {
            show_disks()->trigger();
        }
        m_drives->plug_in(from(), {}, reason, DriveState::locked);
        m_drives->drives[0].mount_point = from();
        m_drives->drives[0].partitions = 1;
        if (change) {
            change(m_drives->drives[0]);
        }
        choose_drive(from());
    }

    // What a drive listed with its details has.
    static DriveDetails some_details() {
        constexpr double usb_2_speed = 480;
        constexpr qint64 part_size = 1000;
        DriveDetails details;
        details.serial = u"0123456789ABCDEF"_s;
        details.connection = u"usb"_s;
        details.usb_speed = usb_2_speed;
        details.usb_version = u"2.10"_s;
        details.removable = true;
        details.medium_removable = true;
        details.table = u"dos"_s;
        details.version = u"FAT32"_s;
        details.partitions.append({.number = 1, .device = u"/dev/sdb1"_s, .size = part_size, .type = u"0x0c"_s,
                                   .file_system = u"vfat"_s, .version = u"FAT32"_s, .holds_files = true});
        return details;
    }

    // Names, sizes and times of everything under the folder.
    static QStringList tree_state(const QString& folder) {
        QStringList state;
        QDirIterator files(folder, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden, QDirIterator::Subdirectories);
        while (files.hasNext()) {
            files.next();
            state.append(u"%1 %2 %3"_s.arg(files.filePath()).arg(files.fileInfo().size())
                             .arg(files.fileInfo().lastModified().toMSecsSinceEpoch()));
        }
        state.sort();
        return state;
    }

    // Runs a dialog step again after delay_milliseconds, unless init() of another test has come in between.
    void retry_step(void (WindowTest::*step)(int), int delay_milliseconds, int tries_left) {
        QTimer::singleShot(delay_milliseconds, this, [this, step, tries_left, generation = m_generation] {
            if (generation == m_generation) {
                (this->*step)(tries_left);
            }
        });
    }

    // A modal no queued answer or dialog step waits for, and no running step works in: rejected and failed with its
    // text, so an unexpected question ends the test instead of hanging it to the suite's time limit. Seen twice in a
    // row, as a step may be closing its own dialog right now.
    void reject_unexpected_modal() {
        auto* modal = QApplication::activeModalWidget();
        const bool waited_for = modal == m_stepped_dialog || !m_answers.isEmpty() || !m_dialog_steps.isEmpty() ||
                                !m_info_steps.isEmpty() || !m_rename_steps.isEmpty() || !m_file_steps.isEmpty();
        if (modal == nullptr || waited_for) {
            m_unexpected_modal = nullptr;
            return;
        }
        if (modal != m_unexpected_modal) {
            m_unexpected_modal = modal;
            return;
        }
        QString text;
        if (const auto* box = qobject_cast<const QMessageBox*>(modal)) {
            text = box->text();
        }
        QTest::qFail(qPrintable(u"an unexpected modal is open: %1 %2"_s.arg(modal->windowTitle(), text)), __FILE__,
                     __LINE__);
        if (auto* dialog = qobject_cast<QDialog*>(modal)) {
            dialog->reject();
        } else {
            modal->close();
        }
    }

    // A step, already taken off its list, in its dialog. The watchdog takes that dialog as waited for while the step
    // runs: a step that waits (a QTRY) lets the watchdog look, and with the step off its list nothing else may be
    // waiting. A failure that throws (button_in, action) ends here: thrown on into the dialog's event loop, out of a
    // timer, it would crash the whole test program.
    template <typename Step, typename Dialog>
    void run_step(const Step& step, Dialog& dialog) {
        const QScopedValueRollback stepping(m_stepped_dialog, QPointer<QWidget>(&dialog));
        try {
            step(dialog);
        } catch (...) {
            if (!QTest::currentTestFailed()) {
                QTest::qFail("a dialog step threw", __FILE__, __LINE__);
            }
        }
        if (QTest::currentTestFailed()) {
            dialog.reject();
        }
    }

    // In the details window the next time it opens.
    void in_info(const std::function<void(InfoDialog&)>& step) {
        m_info_steps.append(step);
        retry_step(&WindowTest::do_info_step, 0, retry_limit);
    }

    void do_info_step(int tries_left) {
        if (m_info_steps.isEmpty()) {
            return;
        }
        auto* dialog = qobject_cast<InfoDialog*>(QApplication::activeModalWidget());
        if (dialog == nullptr || !dialog->isVisible()) {
            if (tries_left <= 0) {
                m_info_steps.clear();
                QTest::qFail("the expected dialog never opened", __FILE__, __LINE__);
                return;
            }
            retry_step(&WindowTest::do_info_step, retry_milliseconds, tries_left - 1);
            return;
        }
        run_step(m_info_steps.takeFirst(), *dialog);
    }

    // In the next question for a drive's new name.
    void in_rename(const std::function<void(RenameDriveDialog&)>& step) {
        m_rename_steps.append(step);
        retry_step(&WindowTest::do_rename_step, 0, retry_limit);
    }

    void do_rename_step(int tries_left) {
        if (m_rename_steps.isEmpty()) {
            return;
        }
        auto* dialog = qobject_cast<RenameDriveDialog*>(QApplication::activeModalWidget());
        if (dialog == nullptr || !dialog->isVisible()) {
            if (tries_left <= 0) {
                m_rename_steps.clear();
                QTest::qFail("the expected dialog never opened", __FILE__, __LINE__);
                return;
            }
            retry_step(&WindowTest::do_rename_step, retry_milliseconds, tries_left - 1);
            return;
        }
        run_step(m_rename_steps.takeFirst(), *dialog);
    }

    // Chosen in the next dialog for files or a folder, and accepted.
    void pick(const QString& path) {
        m_file_steps.append([path](QFileDialog& dialog) {
            dialog.selectFile(path);
            static_cast<QDialog&>(dialog).accept();
        });
        retry_step(&WindowTest::do_file_step, 0, retry_limit);
    }

    void do_file_step(int tries_left) {
        if (m_file_steps.isEmpty()) {
            return;
        }
        auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget());
        if (dialog == nullptr || !dialog->isVisible()) {
            if (tries_left <= 0) {
                m_file_steps.clear();
                QTest::qFail("the expected file dialog never opened", __FILE__, __LINE__);
                return;
            }
            retry_step(&WindowTest::do_file_step, retry_milliseconds, tries_left - 1);
            return;
        }
        run_step(m_file_steps.takeFirst(), *dialog);
    }

    [[nodiscard]] static QPushButton* rename_button(const RenameDriveDialog& dialog) {
        return dialog.findChild<QPushButton*>(u"rename"_s);
    }

    [[nodiscard]] static QPushButton* cancel_button(const QDialog& dialog) {
        return qobject_cast<QPushButton*>(button_in(dialog, u"Cancel"_s));
    }

    [[nodiscard]] static QLineEdit* name_field(const RenameDriveDialog& dialog) {
        return dialog.findChild<QLineEdit*>(u"label"_s);
    }

    [[nodiscard]] static bool says(const QDialog& dialog, const QString& text) {
        return std::ranges::any_of(dialog.findChildren<QLabel*>(),
                                   [&text](const QLabel* label) { return label->text().contains(text); });
    }

    [[nodiscard]] static QAbstractButton* button_in(const QDialog& dialog, const QString& text) {
        const auto buttons = dialog.findChildren<QAbstractButton*>();
        const auto found = std::ranges::find_if(buttons, [&text](const QAbstractButton* one) {
            return one->text().remove(u'&') == text;
        });
        if (found == buttons.end()) {
            QTest::qFail(qPrintable(u"no such button in the dialog: %1"_s.arg(text)), __FILE__, __LINE__);
            QTest::Internal::throwOnFail();
        }
        return *found;
    }

    // In the next question before a drive is erased.
    void in_dialog(const std::function<void(const PrepareDialog&)>& step) {
        m_dialog_steps.append(step);
        retry_step(&WindowTest::do_step, 0, retry_limit);
    }

    void do_step(int tries_left) {
        if (m_dialog_steps.isEmpty()) {
            return;
        }
        auto* dialog = qobject_cast<PrepareDialog*>(QApplication::activeModalWidget());
        // One that is closing is not the next one.
        if (dialog == nullptr || !dialog->isVisible()) {
            if (tries_left <= 0) {
                m_dialog_steps.clear();
                QTest::qFail("the expected dialog never opened", __FILE__, __LINE__);
                return;
            }
            retry_step(&WindowTest::do_step, retry_milliseconds, tries_left - 1);
            return;
        }
        run_step(m_dialog_steps.takeFirst(), *dialog);
    }

    [[nodiscard]] static QPushButton* erase(const PrepareDialog& dialog) {
        return dialog.findChild<QPushButton*>(u"erase"_s);
    }

    static void type(const PrepareDialog& dialog, const QString& field, const QString& text) {
        auto* edit = dialog.findChild<QLineEdit*>(field);
        QVERIFY2(edit != nullptr, qPrintable(field));
        edit->clear();
        // As pasted: the keyboard of a test has no accents.
        edit->insert(text);
    }

    [[nodiscard]] QStringList listed_drives() const {
        const auto* box = m_window->findChild<QComboBox*>();
        QStringList ids;
        for (int row = 0; row < box->count(); ++row) {
            ids.append(box->itemData(row).toString());
        }
        return ids;
    }

    void choose_drive(const QString& id) {
        auto* box = m_window->findChild<QComboBox*>();
        box->setCurrentIndex(box->findData(id));
        emit box->activated(box->currentIndex());
    }

    void plug_in_image(const std::vector<std::string>& paths, bool usable = true) {
        for (const std::string& path : paths) {
            const fs::path full = fs::path(m_root.toStdString()) / path;
            if (path.ends_with('/')) {
                fs::create_directories(full.parent_path());
            } else {
                on_image::make_file(full, 1);
            }
        }
        m_drives->plug_in(m_root, u"MUSIC"_s);
        if (!usable) {
            return;
        }
        QTRY_COMPARE(listed(), on_image::listed(m_root.toStdString()));
        QTRY_VERIFY(button(u"Add files…"_s)->isEnabled());
    }

    // NOLINTNEXTLINE(misc-no-recursion): as deep as the test's folders
    [[nodiscard]] QString listed(int folder = top_entry) const {
        const Arrangement& list = m_window->model().arrangement();
        if (list.plan().empty()) {
            return {};
        }
        QStringList names;
        for (const int child : list.children(folder)) {
            names.append(list.name(child) + (list.entry(child).folder ? u"(%1)"_s.arg(listed(child)) : QString()));
        }
        return names.join(u' ');
    }

    QString make_source(const QString& name, const std::string& contents) {
        const QString path = m_files.filePath(u"from/"_s + name);
        std::ofstream(path.toStdString(), std::ios::binary) << contents;
        return path;
    }

    static std::unique_ptr<QMimeData> urls(const QList<QUrl>& list) {
        auto data = std::make_unique<QMimeData>();
        data->setUrls(list);
        return data;
    }

    // Removes the keys for the test and puts back what was there, also when an assertion fails mid-way.
    struct SettingsGuard {
        QHash<QString, QVariant> before;
        QStringList keys;
        SettingsGuard() = default;
        SettingsGuard(const SettingsGuard&) = delete;
        SettingsGuard& operator=(const SettingsGuard&) = delete;
        // Moved-from guards restore nothing: their keys are taken.
        SettingsGuard(SettingsGuard&& other) noexcept : before(std::move(other.before)), keys(std::move(other.keys)) {
            other.keys.clear();
        }
        SettingsGuard& operator=(SettingsGuard&&) = delete;
        ~SettingsGuard() {
            QSettings restored;
            for (const QString& key : keys) {
                const QVariant value = before.value(key);
                if (value.isValid()) {
                    restored.setValue(key, value);
                } else {
                    restored.remove(key);
                }
            }
        }
    };

    // What a drag of the list's columns saves.
    [[nodiscard]] static QStringList column_keys() {
        return {u"window/list_header"_s, u"window/list_header_columns"_s, u"window/list_header_weights"_s};
    }

    [[nodiscard]] SettingsGuard clear_settings(const QStringList& keys) {
        QSettings settings;
        SettingsGuard guard;
        guard.keys = keys;
        for (const QString& key : keys) {
            guard.before.insert(key, settings.value(key));
            settings.remove(key);
        }
        return guard;
    }

    // A drag entered and dropped at the place, as the view's viewport gets them; the drop's action back.
    Qt::DropAction drag_drop(const QPointF& place, const QMimeData* data, Qt::DropActions actions,
                             bool accepted = true) {
        auto* view = m_window->findChild<DriveView*>();
        // What a drag event is made of changed with Qt 6.12.
        const std::conditional_t<(QT_VERSION >= QT_VERSION_CHECK(6, 12, 0)), QPointF, QPoint> where(
            static_cast<std::conditional_t<(QT_VERSION >= QT_VERSION_CHECK(6, 12, 0)), qreal, int>>(place.x()),
            static_cast<std::conditional_t<(QT_VERSION >= QT_VERSION_CHECK(6, 12, 0)), qreal, int>>(place.y()));
        QDragEnterEvent enter(where, actions, data, Qt::LeftButton, Qt::NoModifier);
        enter.setDropAction(Qt::MoveAction);
        QApplication::sendEvent(view->viewport(), &enter);
        QDropEvent drop(where, actions, data, Qt::LeftButton, Qt::NoModifier);
        drop.setDropAction(Qt::MoveAction);
        QApplication::sendEvent(view->viewport(), &drop);
        if (enter.isAccepted() != accepted || drop.isAccepted() != accepted) {
            QTest::qFail("the drag was not accepted as expected", __FILE__, __LINE__);
        }
        return drop.dropAction();
    }

    void drop(const QStringList& files, int row) {
        QList<QUrl> list;
        for (const QString& file : files) {
            list.append(QUrl::fromLocalFile(file));
        }
        QVERIFY(m_window->model().dropMimeData(urls(list).get(), Qt::CopyAction, row, 0, {}));
    }

    QString m_root;
    QTemporaryDir m_files;
    std::unique_ptr<FakeDrives> m_drives;
    std::unique_ptr<MainWindow> m_window;
    QStringList m_answers;
    int m_generation = 0;
    QList<std::function<void(const PrepareDialog&)>> m_dialog_steps;
    QList<std::function<void(InfoDialog&)>> m_info_steps;
    QList<std::function<void(RenameDriveDialog&)>> m_rename_steps;
    QList<std::function<void(QFileDialog&)>> m_file_steps;
    // While the question is open.
    std::function<void()> m_before_answer;
    QTimer m_modal_watchdog;
    // What reaches the test's silent output; made by listen() in the cases that check sound.
    std::unique_ptr<SoundMonitor> m_sound;
    // Null once the widget is gone, so a later modal at its address is not taken for it.
    QPointer<QWidget> m_unexpected_modal;
    // The dialog of the step that runs now.
    QPointer<QWidget> m_stepped_dialog;
};

} // namespace

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over (CMakeLists.txt)
extern "C" int __real_syncfs(int file);

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __wrap_syncfs(int file) {
    if (fails_a_flush().exchange(false)) {
        errno = EIO;
        return -1;
    }
    return __real_syncfs(file);
}

int main(int argc, char** argv) {
    qputenv("QT_QPA_PLATFORM", "offscreen");
    const QTemporaryDir settings;
    qputenv("XDG_CONFIG_HOME", settings.path().toUtf8());
    // Converted songs wait in a cache folder of the test's own.
    const QTemporaryDir cache;
    qputenv("XDG_CACHE_HOME", cache.path().toUtf8());
    // The file dialogs as Qt's own widgets, whatever the desktop's: a test picks in them.
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    const QApplication application(argc, argv);
    install_translations(*QCoreApplication::instance(), QLocale(QLocale::English));
    // Without a mounted image there is no argument, or one for Qt Test.
    const std::span arguments(argv, static_cast<std::size_t>(argc));
    const bool on_image = argc > 1 && fs::is_directory(arguments[1]);
    WindowTest test(on_image ? QString::fromLocal8Bit(arguments[1]) : QString());
    if (on_image) {
        // Qt Test gets the others.
        arguments[1] = arguments[0];
    }
    return QTest::qExec(&test, on_image ? argc - 1 : argc, &arguments[on_image ? 1 : 0]);
}

#include "window_test.moc"
