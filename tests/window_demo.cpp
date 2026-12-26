// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The window for looking at and for input on a virtual display, on no drive of the computer: folders that stand for
// drives (nothing is mounted or ejected), or one loop device, really mounted and ejected through UDisks.
#include "app_icon.h"
#include "main_window.h"
#include "user_manual.h"

#include "fake_drives.h"
#include "translations.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QDir>

#include <cstdlib>
#include <print>

using namespace Qt::StringLiterals;
using namespace tidystick;

namespace {

// Of everything UDisks knows only the one loop device.
class OneLoopDevice : public DriveSource {
    Q_OBJECT

public:
    explicit OneLoopDevice(const QString& device) : m_device(device), m_drives(sources(device)) {
        connect(&m_drives, &Drives::changed, this, &DriveSource::changed);
        connect(&m_drives, &Drives::mounted, this, &DriveSource::mounted);
        connect(&m_drives, &Drives::mount_failed, this, &DriveSource::mount_failed);
        connect(&m_drives, &Drives::ejected, this, &DriveSource::ejected);
        connect(&m_drives, &Drives::eject_failed, this, &DriveSource::eject_failed);
        connect(&m_drives, &Drives::prepared, this, &DriveSource::prepared);
        connect(&m_drives, &Drives::prepare_failed, this, &DriveSource::prepare_failed);
        connect(&m_drives, &Drives::renamed, this, &DriveSource::renamed);
        connect(&m_drives, &Drives::rename_failed, this, &DriveSource::rename_failed);
    }

    [[nodiscard]] QList<Drive> list() const override {
        QList<Drive> list = m_drives.list();
        // Its part with the files may be a partition.
        list.removeIf([this](const Drive& drive) { return !drive.id.startsWith(m_device + u'@'); });
        return list;
    }

    [[nodiscard]] DriveService service() const override { return m_drives.service(); }
    [[nodiscard]] std::optional<DriveDetails> details(const QString& id) const override { return m_drives.details(id); }
    void refresh() override { m_drives.refresh(); }

    void mount(const QString& id) override {
        if (is_ours(id)) {
            m_drives.mount(id);
        } else {
            qWarning() << "not the loop device, ignored:" << id;
        }
    }

    void eject(const QString& id) override {
        if (is_ours(id)) {
            m_drives.eject(id);
        } else {
            qWarning() << "not the loop device, ignored:" << id;
        }
    }

    // The library refuses loop devices.
    void prepare(const Drive& seen, const Preparation& preparation) override {
        if (is_ours(seen.id)) {
            m_drives.prepare(seen, preparation);
        } else {
            qWarning() << "not the loop device, ignored:" << seen.id;
        }
    }

    // The library refuses loop devices here too.
    void rename(const Drive& seen, const QString& label) override {
        if (is_ours(seen.id)) {
            m_drives.rename(seen, label);
        } else {
            qWarning() << "not the loop device, ignored:" << seen.id;
        }
    }

private:
    static DriveSources sources(const QString& device) {
        DriveSources sources;
        sources.loop_devices = {device};
        sources.may_ask = false;
        return sources;
    }

    [[nodiscard]] bool is_ours(const QString& id) const { return std::ranges::contains(list(), id, &Drive::id); }

    QString m_device;
    Drives m_drives;
};

} // namespace

int main(int argc, char** argv) {
    const QApplication application(argc, argv);
    QCoreApplication::setApplicationName(u"tidystick-demo"_s);
    QCoreApplication::setApplicationVersion(u"demo"_s);
    QGuiApplication::setApplicationDisplayName(u"Tidystick"_s);
    QGuiApplication::setWindowIcon(app_icon());
    QCommandLineParser parser;
    const QCommandLineOption language(u"language"_s, u"Language of the texts."_s, u"code"_s, u"en"_s);
    const QCommandLineOption loop(u"loop"_s, u"The loop device to list."_s, u"device"_s);
    const QCommandLineOption locked(u"locked"_s, u"The folders are locked: slider, boot, damaged, foreign, password or empty."_s, u"reason"_s);
    const QCommandLineOption disks(u"disks"_s, u"The folders are external hard disks."_s);
    const QCommandLineOption no_service(u"no-service"_s, u"As if UDisks did not run."_s);
    parser.addOptions({language, loop, locked, disks, no_service});
    parser.addPositionalArgument(u"folder"_s, u"Folders that stand for drives."_s);
    parser.process(application);
    static const QMap<QString, DriveReason> reasons{{u"slider"_s, DriveReason::write_protected},
                                                     {u"boot"_s, DriveReason::boot_image},
                                                     {u"damaged"_s, DriveReason::mounted_read_only},
                                                     {u"foreign"_s, DriveReason::other_file_system},
                                                     {u"password"_s, DriveReason::other_file_system},
                                                     {u"empty"_s, DriveReason::no_file_system}};
    if (parser.isSet(locked) && !reasons.contains(parser.value(locked))) {
        std::println(stderr, "Unknown --locked reason: {} (one of: slider, boot, damaged, foreign, password, empty)",
                     parser.value(locked).toStdString());
        return EXIT_FAILURE;
    }
    // Clashing options are refused, not silently dropped.
    QStringList clashes;
    if (parser.isSet(loop) &&
        (!parser.positionalArguments().isEmpty() || parser.isSet(locked) || parser.isSet(disks) ||
         parser.isSet(no_service))) {
        clashes.append(u"--loop takes no folders and none of --locked, --disks, --no-service"_s);
    }
    if (parser.isSet(locked) && parser.isSet(disks)) {
        clashes.append(u"--locked and --disks clash"_s);
    }
    if (!clashes.isEmpty()) {
        for (const QString& clash : clashes) {
            std::println(stderr, "{}", clash.toStdString());
        }
        return EXIT_FAILURE;
    }
    const QLocale locale(parser.value(language));
    QLocale::setDefault(locale);
    install_translations(*QCoreApplication::instance(), locale);
    // The demo never opens a browser: the website's address is only printed.
    manual::set_opener([](const QUrl& url) {
        std::println("website: {}", url.toString().toStdString());
        return true;
    });
    std::unique_ptr<DriveSource> drives;
    if (parser.isSet(loop)) {
        drives = std::make_unique<OneLoopDevice>(parser.value(loop));
    } else {
        auto fake = std::make_unique<FakeDrives>();
        fake->service_state = parser.isSet(no_service) ? DriveService::missing : DriveService::ready;
        for (const QString& folder : parser.positionalArguments()) {
            if (parser.isSet(locked)) {
                fake->plug_in(folder, {}, reasons.value(parser.value(locked)), DriveState::locked);
                if (parser.value(locked) == u"password"_s) {
                    fake->drives.last().file_system = u"BitLocker"_s;
                }
                fake->drives.last().write_protected = parser.value(locked) == u"slider"_s;
                if (parser.value(locked) == u"damaged"_s || parser.value(locked) == u"boot"_s) {
                    // What is on it is counted before it is prepared (here: only as if).
                    fake->drives.last().mount_point = folder;
                }
            } else if (parser.isSet(disks)) {
                fake->plug_in_disk(folder, QDir(folder).dirName());
            } else {
                fake->plug_in(folder, QDir(folder).dirName());
            }
        }
        drives = std::move(fake);
    }
    MainWindow window(*drives);
    window.show();
    return QCoreApplication::exec();
}

#include "window_demo.moc"
