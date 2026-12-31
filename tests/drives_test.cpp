// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The drives library against a fake UDisks on a private bus.
#include "drive.h"
#include "find_drives.h"
#include "preparation.h"

#include <QByteArrayList>
#include <QCoreApplication>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusVirtualObject>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QProcess>
#include <QSemaphore>
#include <QSet>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <tuple>
#include <utility>

#include <sys/sysmacros.h>

using namespace Qt::StringLiterals;
using namespace tidystick;

namespace {

constexpr qint64 stick_size = 15'623'782'400;
constexpr qint64 card_size = 4'000'000'000;
constexpr qint64 partition_offset = 1'048'576;
constexpr qint64 free_bytes = 123'456;
constexpr quint64 plugged_in_at = 1'800'000'000'000'000;
// Where the fake udev records are, in the fake sysfs's folder, and the number of the USB device node they are named by
// (major 189 is the kernel's usbdev).
const QString udev_folder = u"udev"_s;
constexpr unsigned usb_device_major = 189;
constexpr unsigned usb_device_minor = 386;
// How much later than its reader a card came.
constexpr quint64 card_later = 90'000'000;
// A medium detected this much later than its device tells a reader (drives/find_drives.cpp, late_medium_microseconds).
constexpr quint64 late_medium = 10'000'000;
// "sdb", before a partition's number.
constexpr qsizetype disk_name_length = 3;
constexpr unsigned scsi_major = 8;
constexpr unsigned minors_per_disk = 16;
// The number of a device the system made on a part (LVM's or RAID's), which is none of the drive's own.
const QString system_holder = u"253:0"_s;
constexpr quint64 active_in_mbr = 0x80;
constexpr quint64 active_in_gpt = 0x4;
// What a USB 2 port negotiates, in Mbit/s.
constexpr double usb_2_speed = 480;

// What the system tells of a drive with so much free.
std::optional<FreeSpace> told(qint64 bytes) {
    constexpr qint64 cluster_bytes = 4096;
    return FreeSpace{.bytes = bytes, .cluster_bytes = cluster_bytes};
}
// Where the calls that prepare a drive carry what, by UDisks' own order.
constexpr qsizetype table_options_argument = 1;
constexpr qsizetype start_argument = 0;
constexpr qsizetype size_argument = 1;
constexpr qsizetype type_argument = 2;
constexpr qsizetype name_argument = 3;
constexpr qsizetype partition_options_argument = 4;
constexpr qsizetype file_system_argument = 5;
constexpr qsizetype file_system_options_argument = 6;
// What a call that may ask the user for no password is given.
const QVariantMap no_question{{u"auth.no_user_interaction"_s, true}};
constexpr int many_answers = 1000;
// The late lists in a row after which the library stops waiting for a new one (drives/drives.cpp, most_late_answers, and
// the one after them).
constexpr int late_until_given_up = 4;
// The kernel's number for the disk with its medium, and how UDisks' time of a drive differs after a restart of it.
constexpr int disk_sequence = 27;
constexpr quint64 restart_later = 143;
constexpr int no_more_signals_ms = 200;
constexpr std::chrono::seconds answer_limit{5};
// A limit the fake answers in the tests never make it to.
constexpr std::chrono::milliseconds short_patience{10};
// How long the library waits for the "may this user write" answer in the eject test, and how long that test waits
// before looking whether the eject still waits.
constexpr std::chrono::milliseconds write_answer_patience{500};
constexpr int looked_while_waiting_ms = 150;
// Between the tries to open a drive after its old mount, and how many there are (drives/drives.cpp, most_settling_tries).
constexpr std::chrono::milliseconds short_settling{20};
constexpr int settling_tries = 3;
// How long UDisks may be away in the tests before it is asked again, and how often it then is (drives/drives.cpp,
// most_absence_tries): each wait twice the one before.
constexpr std::chrono::milliseconds short_absence{20};
constexpr int absence_tries = 5;
constexpr std::chrono::milliseconds longest_absence = short_absence * (1 << absence_tries);
constexpr auto bus_configuration = R"(<busconfig>
  <type>session</type>
  <listen>unix:tmpdir=%1</listen>
  <auth>EXTERNAL</auth>
  <servicedir>%1/services</servicedir>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
)";

const QString service = QLatin1StringView(udisks::service);

QString block_path(const QString& name) {
    return u"/org/freedesktop/UDisks2/block_devices/"_s + name;
}

QString drive_path(const QString& name) {
    return u"/org/freedesktop/UDisks2/drives/"_s + name;
}

// "sdb1" as the kernel numbers it: 8:17.
quint64 number_of(const QString& name) {
    const auto disk = static_cast<unsigned>(name.at(2).unicode() - u'a');
    return gnu_dev_makedev(scsi_major, (disk * minors_per_disk) + name.mid(disk_name_length).toUInt());
}

// What Manager.CanFormat answers.
struct CanFormat {
    bool can = false;
    QString missing;
};

QDBusArgument& operator<<(QDBusArgument& argument, const CanFormat& answer) {
    argument.beginStructure();
    argument << answer.can << answer.missing;
    argument.endStructure();
    return argument;
}

const QDBusArgument& operator>>(const QDBusArgument& argument, CanFormat& answer) {
    argument.beginStructure();
    argument >> answer.can >> answer.missing;
    argument.endStructure();
    return argument; // NOLINT(bugprone-return-const-ref-from-parameter): the form Qt D-Bus gives this operator
}

class FakeUdisks : public QDBusVirtualObject {
public:
    explicit FakeUdisks(QDBusConnection connection) : bus(std::move(connection)) {}

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes): each test sets and reads them
    Objects objects;
    // "Unmount sdb1", in the order called.
    QStringList calls;
    // The error each call answers, and what else happens on it.
    QHash<QString, QString> errors;
    QHash<QString, std::function<void()>> effects;
    // Calls that are not answered.
    QSet<QString> silent;
    // How many GetManagedObjects calls still get the "no reply in time" error before they are answered.
    int late_objects = 0;
    // What each call was given, and whether the user may be asked for a password.
    QHash<QString, QVariantList> arguments;
    QHash<QString, bool> may_ask;
    // What CanFormat says there is no program for.
    QString missing_tool;
    // The file systems a new table left on the disk, by where they start: what a new partition there shows.
    QHash<quint64, QString> left_behind;
    // NOLINTEND(misc-non-private-member-variables-in-classes)

    // --- The computer's drives ---

    void add_drive(const QString& name, const QVariantMap& differing = {}) {
        QVariantMap drive{{u"ConnectionBus"_s, u"usb"_s},
                          {u"Removable"_s, true},
                          {u"MediaRemovable"_s, true},
                          {u"MediaAvailable"_s, true},
                          {u"Ejectable"_s, true},
                          {u"CanPowerOff"_s, true},
                          {u"Optical"_s, false},
                          {u"Media"_s, QString()},
                          {u"MediaCompatibility"_s, QStringList()},
                          {u"SiblingId"_s, u"/sys/devices/"_s + name},
                          {u"Vendor"_s, u"Verbatim"_s},
                          {u"Model"_s, u"STORE N GO"_s},
                          {u"TimeDetected"_s, QVariant::fromValue(plugged_in_at)},
                          {u"TimeMediaDetected"_s, QVariant::fromValue(plugged_in_at)}};
        drive.insert(differing);
        objects[QDBusObjectPath(drive_path(name))][QLatin1StringView(udisks::drive)] = drive;
    }

    Interfaces& add_block(const QString& name, const QString& drive, qint64 size, const QString& file_system,
                          const QVariantMap& differing = {}) {
        QVariantMap block{{u"Device"_s, QByteArray("/dev/" + name.toLatin1() + '\0')},
                          {u"DeviceNumber"_s, QVariant::fromValue(number_of(name))},
                          {u"Drive"_s, QVariant::fromValue(QDBusObjectPath(drive.isEmpty() ? u"/"_s : drive_path(drive)))},
                          {u"CryptoBackingDevice"_s, QVariant::fromValue(QDBusObjectPath(u"/"_s))},
                          {u"Size"_s, QVariant::fromValue(static_cast<quint64>(size))},
                          {u"IdType"_s, file_system},
                          {u"IdLabel"_s, QString()},
                          {u"ReadOnly"_s, false},
                          {u"HintIgnore"_s, false},
                          {u"HintSystem"_s, false},
                          {u"Configuration"_s, QVariant::fromValue(QList<ConfigurationLine>())}};
        block.insert(differing);
        Interfaces& interfaces = objects[QDBusObjectPath(block_path(name))];
        interfaces[QLatin1StringView(udisks::block)] = block;
        if (!file_system.isEmpty() && !file_system.startsWith("crypto"_L1)) {
            interfaces[QLatin1StringView(udisks::file_system)] = {
                {u"MountPoints"_s, QVariant::fromValue(QByteArrayList())}};
        }
        return interfaces;
    }

    // A drive with a partition table and these partitions of it.
    void add_disk(const QString& name, const QString& drive, qint64 size = stick_size, const QString& table = u"dos"_s) {
        add_block(name, drive, size, QString())[QLatin1StringView(udisks::partition_table)] = {{u"Type"_s, table}};
    }

    void add_partition(const QString& name, const QString& drive, const QString& file_system,
                       const QVariantMap& differing = {}, const QVariantMap& differing_block = {}) {
        const int number = name.mid(disk_name_length).toInt();
        QVariantMap partition{{u"Table"_s, QVariant::fromValue(QDBusObjectPath(block_path(name.left(disk_name_length))))},
                              {u"Type"_s, u"0x0c"_s},
                              {u"Flags"_s, QVariant::fromValue(quint64{0})},
                              {u"Number"_s, static_cast<uint>(number)},
                              {u"Offset"_s, QVariant::fromValue(static_cast<quint64>(partition_offset * number))},
                              {u"IsContainer"_s, false}};
        partition.insert(differing);
        add_block(name, drive, stick_size / 2, file_system, differing_block)[QLatin1StringView(udisks::partition)] =
            partition;
    }

    // The usual stick: one FAT partition, no label.
    void add_stick(const QString& disk, const QVariantMap& differing = {}) {
        add_drive(u"stick_"_s + disk, differing);
        add_disk(disk, u"stick_"_s + disk);
        add_partition(disk + u'1', u"stick_"_s + disk, u"vfat"_s);
    }

    // A loop device: no drive object, the backing file named.
    void add_loop(const QString& name, const QString& backing_file, const QString& file_system = u"vfat"_s) {
        Interfaces& interfaces = add_block(name, QString(), stick_size, file_system);
        interfaces[QLatin1StringView(udisks::loop)] = {
            {u"BackingFile"_s, QByteArray(backing_file.toLatin1() + '\0')},
            {u"Autoclear"_s, false},
            {u"SetupByUid"_s, QVariant::fromValue(quint32{0})}};
    }

    QVariant& property(const QString& path, const char* interface, const char* name) {
        return objects[QDBusObjectPath(path)][QLatin1StringView(interface)][QLatin1StringView(name)];
    }

    void set_mounted(const QString& name, const QStringList& places) {
        QByteArrayList stored;
        for (const QString& place : places) {
            stored.append(place.toUtf8() + '\0');
        }
        property(block_path(name), udisks::file_system, "MountPoints") = QVariant::fromValue(stored);
    }

    QStringList mounted(const QString& name) {
        QStringList places;
        for (const QByteArray& place : qvariant_cast<QByteArrayList>(property(block_path(name), udisks::file_system, "MountPoints"))) {
            places.append(QString::fromUtf8(place.constData()));
        }
        return places;
    }

    // Whether the disk or a partition of it is mounted.
    bool open_somewhere(const QString& disk) const {
        return std::ranges::any_of(objects.keys(), [&](const QDBusObjectPath& path) {
            const Interfaces interfaces = objects.value(path);
            const QVariantMap partition = interfaces.value(QLatin1StringView(udisks::partition));
            const QVariantMap files = interfaces.value(QLatin1StringView(udisks::file_system));
            return (path.path() == block_path(disk) ||
                    partition.value(u"Table"_s).value<QDBusObjectPath>().path() == block_path(disk)) &&
                   !qvariant_cast<QByteArrayList>(files.value(u"MountPoints"_s)).isEmpty();
        });
    }

    // Format with "empty": what holds no file system any more.
    void wipe(const QString& name) {
        property(block_path(name), udisks::block, "IdType") = QString();
        property(block_path(name), udisks::block, "IdLabel") = QString();
        objects[QDBusObjectPath(block_path(name))].remove(QLatin1StringView(udisks::file_system));
    }

    // An empty MBR table on the whole drive.
    void erase(const QString& name) {
        left_behind.clear();
        objects.removeIf([&name, this](const auto& entry) {
            const QVariantMap partition = entry.value().value(QLatin1StringView(udisks::partition));
            if (partition.value(u"Table"_s).template value<QDBusObjectPath>().path() != block_path(name)) {
                return false;
            }
            left_behind.insert(partition.value(u"Offset"_s).toULongLong(),
                               entry.value().value(QLatin1StringView(udisks::block)).value(u"IdType"_s).toString());
            return true;
        });
        wipe(name);
        property(block_path(name), udisks::partition_table, "Type") = u"dos"_s;
    }

    // Whatever changed, as one signal.
    void tell() {
        auto signal = QDBusMessage::createSignal(block_path(u"sdb"_s), u"org.freedesktop.DBus.Properties"_s,
                                                 u"PropertiesChanged"_s);
        signal << QLatin1StringView(udisks::block) << QVariantMap() << QStringList();
        bus.send(signal);
    }

    void tell_added() {
        auto signal = QDBusMessage::createSignal(QLatin1StringView(udisks::root),
                                                 u"org.freedesktop.DBus.ObjectManager"_s, u"InterfacesAdded"_s);
        signal << QVariant::fromValue(QDBusObjectPath(block_path(u"sdb"_s))) << QVariant::fromValue(Interfaces());
        bus.send(signal);
    }

    // The signal of an unplug: an object that is gone and the interfaces it had.
    void tell_removed(const QString& path, const QStringList& interfaces) {
        auto signal = QDBusMessage::createSignal(QLatin1StringView(udisks::root),
                                                 u"org.freedesktop.DBus.ObjectManager"_s, u"InterfacesRemoved"_s);
        signal << QVariant::fromValue(QDBusObjectPath(path)) << interfaces;
        bus.send(signal);
    }

    // Takes the objects out of the list, each with its signal.
    void remove_objects(const QList<QDBusObjectPath>& paths) {
        for (const QDBusObjectPath& path : paths) {
            tell_removed(path.path(), objects.take(path).keys());
        }
    }

    // The blocks of a drive, its partitions among them.
    QList<QDBusObjectPath> blocks_of(const QString& drive) const {
        QList<QDBusObjectPath> found;
        for (auto object = objects.cbegin(); object != objects.cend(); ++object) {
            const QVariantMap block = object.value().value(QLatin1StringView(udisks::block));
            if (block.value(u"Drive"_s).value<QDBusObjectPath>().path() == drive) {
                found.append(object.key());
            }
        }
        return found;
    }

    // PowerOff: the device leaves the bus, its drive and blocks with it.
    void power_off(const QString& name) {
        remove_objects(blocks_of(drive_path(name)) << QDBusObjectPath(drive_path(name)));
    }

    // Eject: the medium is gone, the drive stays, and so does the empty whole device.
    void eject_medium(const QString& name) {
        property(drive_path(name), udisks::drive, "MediaAvailable") = false;
        for (const QDBusObjectPath& path : blocks_of(drive_path(name))) {
            if (objects.value(path).contains(QLatin1StringView(udisks::partition))) {
                remove_objects({path});
                continue;
            }
            property(path.path(), udisks::block, "Size") = QVariant::fromValue(quint64{0});
            property(path.path(), udisks::block, "IdType") = QString();
            property(path.path(), udisks::block, "IdLabel") = QString();
            objects[path].remove(QLatin1StringView(udisks::file_system));
            objects[path].remove(QLatin1StringView(udisks::partition_table));
        }
    }

    // Leaves the bus as soon as the call being answered is done with.
    void die() {
        bus = QDBusConnection(u"never opened"_s);
        QTimer::singleShot(0, this, [] {
            QDBusConnection(u"server"_s).unregisterObject(QLatin1StringView(udisks::root), QDBusConnection::UnregisterTree);
            QDBusConnection::disconnectFromBus(u"server"_s);
        });
    }

    QString introspect(const QString& /*path*/) const override {
        return {};
    }

    bool handleMessage(const QDBusMessage& message, const QDBusConnection& connection) override {
        if (message.member() == "GetManagedObjects"_L1) {
            if (late_objects > 0) {
                --late_objects;
                connection.send(message.createErrorReply(u"org.freedesktop.DBus.Error.NoReply"_s, u"too late"_s));
                return true;
            }
            connection.send(message.createReply(QVariant::fromValue(objects)));
            return true;
        }
        const QString name = message.path().section(u'/', -1);
        const QString call = message.member() + u' ' + name;
        calls.append(call);
        arguments[call] = message.arguments();
        may_ask[call] = message.isInteractiveAuthorizationAllowed();
        if (const auto effect = effects.value(call)) {
            effect();
        }
        if (silent.contains(call)) {
            return true;
        }
        if (errors.contains(call)) {
            connection.send(message.createErrorReply(errors.value(call), u"refused"_s));
            return true;
        }
        // Which error the real UDisks gives then is not known here.
        if (message.member() == "Format"_L1 && open_somewhere(name)) {
            connection.send(message.createErrorReply(u"org.freedesktop.UDisks2.Error.DeviceBusy"_s, u"mounted"_s));
            return true;
        }
        // The desktop opens the old file system that the new partition shows before UDisks has wiped it.
        if (const QString left = left_behind.value(message.arguments().value(start_argument).toULongLong());
            message.member() == "CreatePartitionAndFormat"_L1 && !left.isEmpty()) {
            const QString drive = property(block_path(name), udisks::block, "Drive").value<QDBusObjectPath>().path();
            add_partition(name + u'1', drive.section(u'/', -1), left);
            set_mounted(name + u'1', {u"/media/me/OLD"_s});
            connection.send(message.createErrorReply(
                u"org.freedesktop.UDisks2.Error.Failed"_s,
                u"Error wiping newly created partition: Failed to open the device: Device or resource busy"_s));
            tell();
            return true;
        }
        QVariantList answer;
        if (message.member() == "Mount"_L1) {
            set_mounted(name, {u"/media/me/"_s + name});
            answer.append(u"/media/me/"_s + name);
        } else if (message.member() == "Unmount"_L1) {
            set_mounted(name, mounted(name).mid(1));
        } else if (message.member() == "CanFormat"_L1) {
            answer.append(QVariant::fromValue(CanFormat{.can = missing_tool.isEmpty(), .missing = missing_tool}));
        } else if (message.member() == "PowerOff"_L1) {
            power_off(name);
        } else if (message.member() == "Eject"_L1) {
            eject_medium(name);
        } else if (message.member() == "SetLabel"_L1) {
            property(block_path(name), udisks::block, "IdLabel") = message.arguments().at(0).toString();
        } else if (message.member() == "Format"_L1 && message.arguments().value(0).toString() == "empty"_L1) {
            wipe(name);
        } else if (message.member() == "Format"_L1) {
            erase(name);
        } else if (message.member() == "CreatePartitionAndFormat"_L1) {
            const auto file_system_options = qdbus_cast<QVariantMap>(message.arguments().at(file_system_options_argument));
            const QString drive = property(block_path(name), udisks::block, "Drive").value<QDBusObjectPath>().path();
            add_partition(name + u'1', drive.section(u'/', -1), message.arguments().at(file_system_argument).toString(), {},
                          {{u"IdLabel"_s, file_system_options.value(u"label"_s).toString()}});
            answer.append(QVariant::fromValue(QDBusObjectPath(block_path(name + u'1'))));
        }
        connection.send(message.createReply(answer));
        tell();
        return true;
    }

private:
    QDBusConnection bus;
};

class DrivesTest : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();

    void a_stick_without_a_label();
    void a_card_in_a_reader_that_looks_like_a_stick();
    void a_medium_late_by_more_than_the_limit_tells_a_reader_data();
    void a_medium_late_by_more_than_the_limit_tells_a_reader();
    void an_empty_reader_is_not_listed();
    void a_disk_is_told_from_a_stick_data();
    void a_disk_is_told_from_a_stick();
    void a_card_in_a_built_in_slot();
    void drives_never_listed_data();
    void drives_never_listed();
    void places_of_the_system_data();
    void places_of_the_system();
    void places_of_the_user_data();
    void places_of_the_user();
    void the_systems_disk_under_an_encrypted_part();
    void the_systems_disk_under_lvm_as_sysfs_tells();
    void a_disk_in_fstab();
    void states_data();
    void states();
    void an_iso_image_on_the_whole_device_data();
    void an_iso_image_on_the_whole_device();
    void read_only_once_mounted_data();
    void read_only_once_mounted();
    void details_of_a_stick();
    void details_of_a_drive_without_a_table();
    void details_of_a_stick_not_on_usb_sysfs();
    void details_follow_the_list();
    void the_usable_partition_among_several();
    void an_empty_part_beside_the_files();
    void a_boot_partition_beside_the_files();
    void a_drive_without_a_partition_table();
    void an_encrypted_drive();
    void an_extended_partition_does_not_count();
    void another_card_gets_another_id();
    void two_sticks_taken_for_one_drive();
    void a_system_disk_taken_for_one_drive_with_a_stick();
    void in_the_order_plugged_in();

    void changes_are_told();
    void no_change_no_signal();
    void refresh_reads_the_free_space();
    void udisks_not_there_then_there();
    void a_restart_of_udisks_keeps_the_same_drive_data();
    void a_restart_of_udisks_keeps_the_same_drive();
    void a_drive_kept_over_a_restart_is_still_told_from_another();
    void no_bus_at_all();

    void mounting();
    void the_part_with_the_files_is_not_the_first();
    void mounting_a_mounted_one();
    void mounting_one_of_another_user();
    void mounting_one_whose_path_is_gone();
    void mounting_a_locked_one();
    void mounting_one_the_desktop_mounts_meanwhile();
    void mounting_one_that_comes_read_only();
    void mounting_one_unmounted_or_moved_meanwhile();
    void pulled_out_while_mounting();
    void mounting_after_the_card_was_changed();
    void mounting_fails_data();
    void mounting_fails();
    void mounting_twice_at_once();
    void a_job_while_the_list_is_answered_late();
    void mounting_while_the_list_stays_late_data();
    void mounting_while_the_list_stays_late();
    void a_refused_mount_while_the_list_stays_late_data();
    void a_refused_mount_while_the_list_stays_late();
    void mounting_a_mounted_one_while_the_list_stays_late_data();
    void mounting_a_mounted_one_while_the_list_stays_late();
    void a_mount_whose_answer_takes_too_long_data();
    void a_mount_whose_answer_takes_too_long();
    void a_read_only_mount_whose_answer_takes_too_long();
    void a_warned_drive_whose_answer_takes_too_long();
    void a_remount_while_the_answer_is_out();

    void ejecting();
    void ejecting_every_part();
    void ejecting_one_not_mounted();
    void ejecting_one_unmounted_elsewhere();
    void ejecting_a_locked_one();
    void ejecting_an_encrypted_one();
    void ejecting_without_power_off_data();
    void ejecting_without_power_off();
    void ejecting_without_asking_the_user_data();
    void ejecting_without_asking_the_user();
    void a_port_nobody_can_reach();
    void a_reader_known_by_its_usb_id_data();
    void a_reader_known_by_its_usb_id();
    void space_after_a_failed_eject();
    void the_free_space_of_a_remounted_drive_is_asked_anew();
    void deleted_while_a_drive_is_asked();
    void a_dying_drive_answers_in_the_end();
    void ejecting_waits_for_the_space_asked();
    void preparing_waits_for_the_space_asked();
    void renaming_waits_for_the_space_asked();
    void ejecting_fails_data();
    void ejecting_fails();
    void ejecting_with_the_last_call_failing_data();
    void ejecting_with_the_last_call_failing();
    void ejecting_one_the_system_uses_a_part_of();
    void ejecting_an_encrypted_one_the_system_uses();
    void ejecting_an_encrypted_one_left_unmounted();
    void ejecting_waits_for_the_write_answer_asked();
    void ejecting_one_mounted_again_and_again();
    void ejecting_while_the_list_stays_late_data();
    void ejecting_while_the_list_stays_late();
    void ejecting_one_mounted_since_while_the_list_stays_late_data();
    void ejecting_one_mounted_since_while_the_list_stays_late();
    void pulled_out_while_ejecting();
    void udisks_dies_while_ejecting();
    void udisks_restarts_while_ejecting_data();
    void udisks_restarts_while_ejecting();

    void preparing_data();
    void preparing();
    void preparing_a_locked_one_data();
    void preparing_a_locked_one();
    void a_marked_drive_with_a_second_part();
    void preparing_one_that_takes_no_writes();
    void preparing_and_renaming_a_loop_device_are_refused();
    void preparing_one_that_is_not_as_it_was_seen_data();
    void preparing_one_that_is_not_as_it_was_seen();
    void preparing_one_changed_while_it_is_unmounted();
    void preparing_one_made_to_start_a_computer_meanwhile();
    void preparing_one_open_read_only();
    void preparing_one_open_read_only_made_to_start_a_computer();
    void an_unreadable_part_beside_the_whole_device();
    void a_part_beside_the_whole_device_shown();
    void udisks_dies_while_preparing();
    void preparing_after_the_card_was_changed();
    void preparing_while_the_list_stays_late_data();
    void preparing_while_the_list_stays_late();
    void preparing_a_drive_never_listed();
    void preparing_without_the_tool();
    void preparing_one_in_use();
    void preparing_one_the_system_uses_a_part_of();
    void preparing_fails_before_anything_is_lost_data();
    void preparing_fails_before_anything_is_lost();
    void the_old_file_system_is_not_wiped_data();
    void the_old_file_system_is_not_wiped();
    void the_new_table_fails_after_the_old_file_system_went_data();
    void the_new_table_fails_after_the_old_file_system_went();
    void another_card_after_the_old_file_system_went();
    void the_desktop_opens_the_new_partition_at_once_data();
    void the_desktop_opens_the_new_partition_at_once();
    void preparing_fails_after_the_old_contents_went();
    void pulled_out_while_preparing();
    void the_other_of_two_sticks_is_not_prepared();
    void the_second_of_two_sticks_taken_for_one_drive();
    void preparing_without_asking_the_user();
    void renaming_data();
    void renaming();
    void renaming_leaves_the_other_parts_open();
    void renaming_without_asking_the_user();
    void renaming_to_no_name();
    void renaming_to_a_name_that_does_not_fit_data();
    void renaming_to_a_name_that_does_not_fit();
    void renaming_one_that_is_not_usable_data();
    void renaming_one_that_is_not_usable();
    void renaming_one_that_is_not_as_it_was_seen();
    void renaming_one_changed_while_it_is_unmounted();
    void renaming_one_made_to_start_a_computer_meanwhile();
    void a_drive_marked_to_start_a_computer_meanwhile_data();
    void a_drive_marked_to_start_a_computer_meanwhile();
    void renaming_one_in_use();
    void renaming_fails_data();
    void renaming_fails();
    void renaming_after_the_card_was_changed();
    void renaming_while_the_list_stays_late_data();
    void renaming_while_the_list_stays_late();
    void work_that_is_done_while_the_list_stays_late_data();
    void work_that_is_done_while_the_list_stays_late();
    void udisks_dies_while_renaming();
    void names_for_a_prepared_drive_data();
    void names_for_a_prepared_drive();
    void the_one_partition();

    void deleted_in_a_slot();
    void the_list_replaced_in_a_slot_data();
    void the_list_replaced_in_a_slot();

    void a_swap_under_the_same_id_changes_nothing_data();
    void a_swap_under_the_same_id_changes_nothing();
    void a_medium_counted_anew_keeps_its_id_and_is_opened_anew_data();
    void a_medium_counted_anew_keeps_its_id_and_is_opened_anew();
    void an_old_mount_that_stays_is_not_the_new_medium_s_data();
    void an_old_mount_that_stays_is_not_the_new_medium_s();
    void every_old_mount_is_closed();
    void a_new_mount_in_the_place_of_the_old_one_stays();
    void a_medium_counted_anew_while_it_is_opened_data();
    void a_medium_counted_anew_while_it_is_opened();
    void a_drive_is_tried_again_after_its_old_mount_data();
    void a_drive_is_tried_again_after_its_old_mount();
    void udisks_is_asked_again_when_it_stays_away();
    void udisks_that_dies_again_and_again_is_not_asked_for_ever();

private:
    QTemporaryDir folder;
    QProcess daemon;
    QString address;
    std::unique_ptr<QTemporaryDir> sys;
    std::unique_ptr<FakeUdisks> fake;
    std::unique_ptr<Drives> drives;
    std::atomic<qint64> space = free_bytes;
    std::atomic<bool> open_to_user = true;
    QStringList loop_devices;

    QDBusConnection server() const {
        return QDBusConnection(u"server"_s);
    }

    void start_service() const {
        QVERIFY(server().registerService(service));
    }

    DriveSources sources() const {
        return {.bus = QDBusConnection(u"client"_s),
                .sys = sys->path(),
                .mounts = sys->filePath(u"mountinfo"_s),
                .file_systems = sys->filePath(u"filesystems"_s),
                .udev_data = sys->filePath(udev_folder),
                .space = [this](const QString&) { return told(space.load()); },
                .open_to_user = [this](const QString&) { return open_to_user.load(); },
                .patience = answer_limit,
                .settling = short_settling,
                .loop_devices = loop_devices};
    }

    // The list read once.
    QList<Drive> start() {
        drives = std::make_unique<Drives>(sources());
        QSignalSpy changed(drives.get(), &Drives::changed);
        if (!changed.wait() || drives->service() != DriveService::ready) {
            QTest::qFail("UDisks was not read", __FILE__, __LINE__);
            return {};
        }
        return drives->list();
    }

    Drive start_with_one() {
        const auto list = start();
        if (list.size() != 1) {
            qWarning() << list.size() << "drives listed, not one";
            return {};
        }
        return list.first();
    }

    // As start_with_one, where the system may ask the user for no password.
    Drive start_quietly() {
        DriveSources quiet = sources();
        quiet.may_ask = false;
        drives = std::make_unique<Drives>(quiet);
        if (!QTest::qWaitFor([this] { return drives->list().size() == 1; })) {
            QTest::qFail("not one drive listed", __FILE__, __LINE__);
            return {};
        }
        return drives->list().first();
    }

    // Whether every call so far said that the user is asked for no password.
    bool asked_for_no_password() const {
        return !fake->calls.isEmpty() && std::ranges::none_of(fake->calls, [this](const QString& call) {
            return fake->may_ask.value(call);
        });
    }

    // A sysfs folder of a block device, its number's link on it.
    void make_sysfs(const QString& name, const QString& place) const {
        const QDir top(sys->path());
        QVERIFY(top.mkpath(place));
        QVERIFY(top.mkpath(u"dev/block"_s));
        const quint64 number = number_of(name);
        const QString text = u"%1:%2"_s.arg(gnu_dev_major(number)).arg(gnu_dev_minor(number));
        write(place + u"/dev"_s, text);
        QVERIFY(QFile::link(top.filePath(place), top.filePath(u"dev/block/"_s + text)));
    }

    void write(const QString& name, const QString& text) const {
        QFile file(QDir(sys->path()).filePath(name));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(text.toUtf8() + '\n');
    }

    // A stick whose disk the kernel gives that number.
    void add_numbered_stick() const {
        fake->add_stick(u"sdb"_s);
        fake->property(block_path(u"sdb1"_s), udisks::block, "IdUUID") = u"1234-ABCD"_s;
        make_sysfs(u"sdb"_s, u"devices/usb1/block/sdb"_s);
        set_disk_sequence(disk_sequence);
    }

    void set_disk_sequence(int number) const {
        write(u"devices/usb1/block/sdb/diskseq"_s, QString::number(number));
    }

    // A stick with four parts, the files on sdb2.
    void add_stick_of_many_parts() const {
        fake->add_drive(u"stick"_s);
        fake->add_disk(u"sdb"_s, u"stick"_s);
        fake->add_partition(u"sdb1"_s, u"stick"_s, u"ext4"_s, {}, {{u"IdLabel"_s, u"LINUX"_s}});
        // Hidden in the table; comes before the others on the drive, but after them in the table.
        fake->add_partition(u"sdb4"_s, u"stick"_s, u"vfat"_s, {{u"Offset"_s, QVariant::fromValue(quint64{1})}},
                            {{u"HintIgnore"_s, true}});
        fake->add_partition(u"sdb2"_s, u"stick"_s, u"exfat"_s, {}, {{u"IdLabel"_s, u"MUSIC"_s}});
        fake->add_partition(u"sdb3"_s, u"stick"_s, u"vfat"_s, {}, {{u"IdLabel"_s, u"MORE"_s}});
    }

    // A stick whose second part belongs to a volume group in use.
    void add_stick_the_system_uses() const {
        fake->add_stick(u"sdb"_s);
        fake->add_partition(u"sdb2"_s, u"stick_sdb"_s, u"LVM2_member"_s);
        make_sysfs(u"sdb2"_s, u"devices/usb/sdb/sdb2"_s);
        QVERIFY(QDir(sys->path()).mkpath(u"devices/usb/sdb/sdb2/holders/dm-0"_s));
        write(u"devices/usb/sdb/sdb2/holders/dm-0/dev"_s, system_holder);
    }

    // Two sticks of one serial number, so one drive for UDisks; the files of both are open.
    void add_twins() const {
        fake->add_drive(u"twins"_s);
        for (const QString& disk : {u"sdb"_s, u"sdc"_s}) {
            fake->add_disk(disk, u"twins"_s);
            fake->add_partition(disk + u'1', u"twins"_s, u"vfat"_s);
            fake->set_mounted(disk + u'1', {u"/media/me/"_s + disk});
        }
    }

    // One of the two is taken out.
    void remove_disk(const QString& name) const {
        fake->objects.remove(QDBusObjectPath(block_path(name)));
        fake->objects.remove(QDBusObjectPath(block_path(name + u'1')));
    }

    // UDisks reads the time of a drive anew when it starts.
    void give_new_times() const {
        QVariant& time = fake->property(drive_path(u"stick_sdb"_s), udisks::drive, "TimeMediaDetected");
        time = QVariant::fromValue(time.toULongLong() + restart_later);
    }

    void restart_udisks(const std::function<void()>& meanwhile = {}) const {
        server().unregisterService(service);
        QTRY_COMPARE(drives->service(), DriveService::missing);
        QCOMPARE(drives->list(), QList<Drive>());
        give_new_times();
        if (meanwhile) {
            meanwhile();
        }
        start_service();
        QTRY_COMPARE(drives->service(), DriveService::ready);
    }

    // Waits for one answer to a job, which may be a success or a failure.
    template <typename Success, typename Failure>
    std::pair<bool, DriveError> answer_to(const std::function<void()>& job, Success success, Failure failure) {
        const QSignalSpy well(drives.get(), success);
        QSignalSpy badly(drives.get(), failure);
        QEventLoop answered;
        connect(drives.get(), success, &answered, &QEventLoop::quit);
        connect(drives.get(), failure, &answered, &QEventLoop::quit);
        QTimer::singleShot(answer_limit, &answered, &QEventLoop::quit);
        job();
        if (!well.isEmpty() || !badly.isEmpty()) {
            QTest::qFail("answered before the call returned", __FILE__, __LINE__);
            return {false, DriveError::failed};
        }
        answered.exec();
        QCoreApplication::processEvents();
        if (well.size() + badly.size() != 1) {
            QTest::qFail("not exactly one answer", __FILE__, __LINE__);
            return {false, DriveError::failed};
        }
        return {!well.isEmpty(), badly.isEmpty() ? DriveError::failed : badly.first().at(1).value<DriveError>()};
    }

    std::pair<bool, DriveError> mount(const QString& id) {
        return answer_to([&] { drives->mount(id); }, &Drives::mounted, &Drives::mount_failed);
    }

    std::pair<bool, DriveError> eject(const QString& id) {
        return answer_to([&] { drives->eject(id); }, &Drives::ejected, &Drives::eject_failed);
    }

    std::pair<bool, DriveError> prepare(const Drive& seen, const Preparation& preparation = {}) {
        return answer_to([&] { drives->prepare(seen, preparation); }, &Drives::prepared, &Drives::prepare_failed);
    }

    std::pair<bool, DriveError> rename(const Drive& seen, const QString& label) {
        return answer_to([&] { drives->rename(seen, label); }, &Drives::renamed, &Drives::rename_failed);
    }

    // Another drive takes the place of stick_sdb, under the same device names, and UDisks answers the next lists late, so
    // that the library cannot see it.
    void swap_unseen(int late_lists) const {
        const QString drive = drive_path(u"stick_sdb"_s);
        fake->property(drive, udisks::drive, "TimeMediaDetected") = QVariant::fromValue(plugged_in_at + card_later);
        fake->property(drive, udisks::drive, "Model") = u"OTHER"_s;
        fake->property(block_path(u"sdb1"_s), udisks::block, "IdLabel") = u"PHOTOS"_s;
        fake->late_objects = late_lists;
    }

    // At once when `call` is empty, else as soon as UDisks gets that call.
    void swap_unseen_on(const QString& call, int late_lists) const {
        if (call.isEmpty()) {
            swap_unseen(late_lists);
        } else {
            fake->effects[call] = [this, late_lists] { swap_unseen(late_lists); };
        }
    }

    // UDisks answers in time again, and the list shows the drive that is there now.
    void wait_for_the_other_drive() const {
        QTRY_COMPARE(fake->late_objects, 0);
        QTRY_COMPARE(drives->list().size(), 1);
        QTRY_COMPARE(drives->list().first().model, u"OTHER"_s);
    }

    // Another stick or card in the place of sdb, told by nothing but what the kernel and its file system number it by:
    // the same drive for UDisks, the same time, name and sizes.
    void swap_under_the_same_id(bool counted, bool other_volume) const {
        if (counted) {
            set_disk_sequence(disk_sequence + 1);
        }
        if (other_volume) {
            fake->property(block_path(u"sdb1"_s), udisks::block, "IdUUID") = u"5678-ABCD"_s;
        }
    }

    // Lets the bus start UDisks by a program that only notes that it was asked for, and fails.
    void make_udisks_startable() const {
        QFile script(folder.filePath(u"start.sh"_s));
        QVERIFY(script.open(QIODevice::WriteOnly | QIODevice::Truncate));
        script.write("#!/bin/sh\necho >> '" + QFile::encodeName(folder.filePath(u"starts"_s)) + "'\nexit 1\n");
        script.close();
        QVERIFY(script.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QFile activation(folder.filePath(u"services/udisks.service"_s));
        QVERIFY(activation.open(QIODevice::WriteOnly | QIODevice::Truncate));
        activation.write("[D-BUS Service]\nName=" + service.toUtf8() + "\nExec=" + QFile::encodeName(script.fileName()) + "\n");
        activation.close();
        reload_bus();
    }

    void reload_bus() const {
        const auto answer = server().call(QDBusMessage::createMethodCall(
            u"org.freedesktop.DBus"_s, u"/org/freedesktop/DBus"_s, u"org.freedesktop.DBus"_s, u"ReloadConfig"_s));
        QCOMPARE(answer.type(), QDBusMessage::ReplyMessage);
    }

    // How often UDisks was asked for while it was away.
    qsizetype starts() const {
        QFile notes(folder.filePath(u"starts"_s));
        return notes.open(QIODevice::ReadOnly) ? notes.readAll().count('\n') : 0;
    }

    // Whether a call was made that loses what is on a drive.
    bool erased_something() const {
        return std::ranges::any_of(fake->calls, [](const QString& call) {
            return call.startsWith("Format "_L1) || call.startsWith("CreatePartition"_L1);
        });
    }
};

void DrivesTest::initTestCase() {
    qDBusRegisterMetaType<QByteArrayList>();
    qDBusRegisterMetaType<CanFormat>();
    qDBusRegisterMetaType<Interfaces>();
    qDBusRegisterMetaType<Objects>();
    qDBusRegisterMetaType<ConfigurationLine>();
    qDBusRegisterMetaType<QList<ConfigurationLine>>();
    QVERIFY(QDir(folder.path()).mkdir(u"services"_s));
    QFile configuration(folder.filePath(u"bus.conf"_s));
    QVERIFY(configuration.open(QIODevice::WriteOnly));
    configuration.write(QString::fromLatin1(bus_configuration).arg(folder.path()).toUtf8());
    configuration.close();
    daemon.start(u"dbus-daemon"_s, {u"--config-file="_s + configuration.fileName(), u"--nofork"_s, u"--nopidfile"_s,
                                    u"--print-address=1"_s});
    QVERIFY2(daemon.waitForReadyRead(), "no dbus-daemon");
    address = QString::fromUtf8(daemon.readLine()).trimmed();
    QVERIFY(QDBusConnection::connectToBus(address, u"client"_s).isConnected());
}

void DrivesTest::cleanupTestCase() {
    QDBusConnection::disconnectFromBus(u"client"_s);
    daemon.kill();
    daemon.waitForFinished();
}

void DrivesTest::init() {
    QVERIFY(QDBusConnection::connectToBus(address, u"server"_s).isConnected());
    sys = std::make_unique<QTemporaryDir>();
    space = free_bytes;
    open_to_user = true;
    loop_devices.clear();
    // As /proc/filesystems tells them.
    write(u"filesystems"_s, u"nodev\tsysfs\n\text4\n\tvfat\n\texfat"_s);
    fake = std::make_unique<FakeUdisks>(server());
    QVERIFY(server().registerVirtualObject(QLatin1StringView(udisks::root), fake.get(), QDBusConnection::SubPath));
    start_service();
}

void DrivesTest::cleanup() {
    drives.reset();
    if (QFile::remove(folder.filePath(u"services/udisks.service"_s))) {
        QFile::remove(folder.filePath(u"starts"_s));
        reload_bus();
    }
    server().unregisterObject(QLatin1StringView(udisks::root), QDBusConnection::UnregisterTree);
    fake.reset();
    QDBusConnection::disconnectFromBus(u"server"_s);
}

void DrivesTest::a_stick_without_a_label() {
    fake->add_stick(u"sdb"_s);
    const Drive drive = start_with_one();
    QCOMPARE(drive.device, u"/dev/sdb1"_s);
    QCOMPARE(drive.label, QString());
    QCOMPARE(drive.maker, u"Verbatim"_s);
    QCOMPARE(drive.model, u"STORE N GO"_s);
    QCOMPARE(drive.size, stick_size);
    QCOMPARE(drive.part_size, stick_size / 2);
    QCOMPARE(drive.kind, DriveKind::stick);
    QCOMPARE(drive.file_system, u"vfat"_s);
    QCOMPARE(drive.partitions, 1);
    QCOMPARE(drive.mount_point, QString());
    QVERIFY(!drive.free_space);
    QCOMPARE(drive.state, DriveState::usable);
    QCOMPARE(drive.reason, DriveReason::none);
}

// A reader with no reader word in its name: the card's later time tells that it is one.
void DrivesTest::a_card_in_a_reader_that_looks_like_a_stick() {
    fake->add_drive(u"reader"_s, {{u"Vendor"_s, u"Generic"_s},
                                  {u"Model"_s, u"STORAGE DEVICE"_s},
                                  {u"TimeMediaDetected"_s, QVariant::fromValue(plugged_in_at + card_later)}});
    fake->add_disk(u"sdb"_s, u"reader"_s, card_size);
    fake->add_partition(u"sdb1"_s, u"reader"_s, u"vfat"_s, {}, {{u"IdLabel"_s, u"SONGS"_s}});
    const Drive drive = start_with_one();
    QCOMPARE(drive.kind, DriveKind::card);
    QCOMPARE(drive.label, u"SONGS"_s);
    QCOMPARE(drive.size, card_size);
    QCOMPARE(drive.state, DriveState::usable);
    QVERIFY(eject(drive.id).first);
    QCOMPARE(fake->calls, {u"Eject reader"_s});
}

void DrivesTest::a_medium_late_by_more_than_the_limit_tells_a_reader_data() {
    QTest::addColumn<quint64>("later");
    QTest::addColumn<DriveKind>("kind");
    QTest::newRow("at the limit") << late_medium << DriveKind::stick;
    QTest::newRow("just past it") << late_medium + 1 << DriveKind::card;
}

// A stick's medium comes with it; a card put into a reader later, by more than the limit, tells a reader.
void DrivesTest::a_medium_late_by_more_than_the_limit_tells_a_reader() {
    QFETCH(const quint64, later);
    QFETCH(const DriveKind, kind);
    // A stick's name, no reader word in it: the time alone tells.
    fake->add_stick(u"sdb"_s, {{u"TimeMediaDetected"_s, QVariant::fromValue(plugged_in_at + later)}});
    QCOMPARE(start_with_one().kind, kind);
}

void DrivesTest::an_empty_reader_is_not_listed() {
    fake->add_drive(u"reader"_s, {{u"MediaAvailable"_s, false}, {u"Size"_s, QVariant::fromValue(quint64{0})}});
    fake->add_block(u"sdb"_s, u"reader"_s, 0, QString());
    fake->add_stick(u"sdc"_s);
    QCOMPARE(start_with_one().device, u"/dev/sdc1"_s);
    // Nor one whose empty slot passes for a medium of no size.
    fake->property(drive_path(u"reader"_s), udisks::drive, "MediaAvailable") = true;
    fake->property(block_path(u"sdc1"_s), udisks::block, "IdLabel") = u"CHANGED"_s;
    const QSignalSpy changed(drives.get(), &Drives::changed);
    fake->tell();
    QTRY_COMPARE(changed.size(), 1);
    QCOMPARE(drives->list().size(), 1);
}

void DrivesTest::a_disk_is_told_from_a_stick_data() {
    QTest::addColumn<QVariantMap>("properties");
    QTest::addColumn<DriveKind>("kind");
    const auto fixed = [](const QString& media) {
        return QVariantMap{{u"MediaRemovable"_s, false}, {u"MediaCompatibility"_s, QStringList{media}}};
    };
    QTest::newRow("a disk") << QVariantMap{{u"MediaRemovable"_s, false}, {u"Removable"_s, false}} << DriveKind::disk;
    // "Removable" is about the USB port, which every USB disk hangs on.
    QTest::newRow("a disk on USB") << QVariantMap{{u"MediaRemovable"_s, false}, {u"Removable"_s, true}} << DriveKind::disk;
    QTest::newRow("a stick known by its name") << fixed(u"thumb"_s) << DriveKind::stick;
    QTest::newRow("a reader known by its name") << fixed(u"flash_sd"_s) << DriveKind::card;
    QTest::newRow("a disk whose dock says it can be taken out") << QVariantMap{} << DriveKind::stick;
}

void DrivesTest::a_disk_is_told_from_a_stick() {
    QFETCH(const QVariantMap, properties);
    QFETCH(const DriveKind, kind);
    fake->add_stick(u"sdb"_s, properties);
    QCOMPARE(start_with_one().kind, kind);
}

void DrivesTest::a_card_in_a_built_in_slot() {
    fake->add_drive(u"slot"_s, {{u"ConnectionBus"_s, u"sdio"_s},
                                {u"Media"_s, u"flash_sd"_s},
                                {u"MediaCompatibility"_s, QStringList{u"flash_sd"_s}},
                                {u"Removable"_s, false},
                                {u"MediaRemovable"_s, false},
                                {u"Ejectable"_s, false},
                                {u"CanPowerOff"_s, false}});
    fake->add_disk(u"sdb"_s, u"slot"_s);
    fake->add_partition(u"sdb1"_s, u"slot"_s, u"exfat"_s);
    const Drive drive = start_with_one();
    QCOMPARE(drive.kind, DriveKind::card);
    QCOMPARE(drive.file_system, u"exfat"_s);
    QCOMPARE(drive.state, DriveState::usable);
}

void DrivesTest::drives_never_listed_data() {
    QTest::addColumn<QVariantMap>("drive");
    QTest::addColumn<QVariantMap>("block");
    QTest::newRow("internal disk") << QVariantMap{{u"ConnectionBus"_s, QString()}, {u"MediaRemovable"_s, false}}
                                   << QVariantMap{{u"HintSystem"_s, true}};
    QTest::newRow("internal disk in a swap frame")
        << QVariantMap{{u"ConnectionBus"_s, QString()}, {u"MediaRemovable"_s, true}} << QVariantMap{};
    QTest::newRow("chip on the board") << QVariantMap{{u"ConnectionBus"_s, u"sdio"_s}, {u"Media"_s, u"flash_mmc"_s}}
                                       << QVariantMap{};
    QTest::newRow("CD") << QVariantMap{{u"Optical"_s, true}} << QVariantMap{};
    QTest::newRow("floppy drive") << QVariantMap{{u"MediaCompatibility"_s, QStringList{u"floppy"_s}}} << QVariantMap{};
    QTest::newRow("hidden by the system") << QVariantMap{} << QVariantMap{{u"HintIgnore"_s, true}};
}

void DrivesTest::drives_never_listed() {
    QFETCH(const QVariantMap, drive);
    QFETCH(const QVariantMap, block);
    fake->add_stick(u"sdb"_s, drive);
    for (const auto& [name, value] : block.asKeyValueRange()) {
        fake->property(block_path(u"sdb"_s), udisks::block, name.toLatin1().constData()) = value;
    }
    fake->add_stick(u"sdc"_s);
    QCOMPARE(start_with_one().device, u"/dev/sdc1"_s);
}

void DrivesTest::places_of_the_system_data() {
    QTest::addColumn<QString>("place");
    for (const auto* place : {"/", "/boot", "/boot/efi", "/efi", "/home", "/home/me", "/usr", "/cdrom",
                              "/run/live/medium", "/data", "/mediathek", "/runner"}) {
        QTest::newRow(place) << QString::fromLatin1(place);
    }
}

void DrivesTest::places_of_the_system() {
    QFETCH(const QString, place);
    fake->add_stick(u"sdb"_s);
    fake->add_partition(u"sdb2"_s, u"stick_sdb"_s, u"ext4"_s);
    fake->set_mounted(u"sdb2"_s, {u"/media/me/backup"_s, place});
    fake->add_stick(u"sdc"_s);
    const Drive other = start_with_one();
    QCOMPARE(other.device, u"/dev/sdc1"_s);
    // Nor by an id from before.
    const QString id = QString(other.id).replace(u"sdc"_s, u"sdb"_s);
    QCOMPARE(eject(id), std::pair(false, DriveError::gone));
    QCOMPARE(fake->calls, QStringList());
}

void DrivesTest::places_of_the_user_data() {
    QTest::addColumn<QString>("place");
    for (const auto* place : {"/media/me/STICK", "/media/STICK", "/run/media/me/STICK", "/mnt", "/mnt/stick", "/home/me/stick"}) {
        QTest::newRow(place) << QString::fromLatin1(place);
    }
}

void DrivesTest::places_of_the_user() {
    QFETCH(const QString, place);
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {place});
    const Drive drive = start_with_one();
    QCOMPARE(drive.mount_point, place);
    QTRY_COMPARE(drives->list().first().free_space, told(free_bytes));
}

void DrivesTest::the_systems_disk_under_an_encrypted_part() {
    fake->add_stick(u"sdb"_s);
    fake->add_partition(u"sdb2"_s, u"stick_sdb"_s, u"crypto_LUKS"_s);
    fake->add_block(u"sdz"_s, QString(), stick_size, u"ext4"_s,
                    {{u"CryptoBackingDevice"_s, QVariant::fromValue(QDBusObjectPath(block_path(u"sdb2"_s)))}});
    fake->set_mounted(u"sdz"_s, {u"/"_s});
    QCOMPARE(start(), QList<Drive>());
}

void DrivesTest::the_systems_disk_under_lvm_as_sysfs_tells() {
    fake->add_stick(u"sdb"_s);
    fake->add_partition(u"sdb2"_s, u"stick_sdb"_s, u"LVM2_member"_s);
    fake->add_block(u"sdz"_s, QString(), stick_size, u"ext4"_s);
    fake->set_mounted(u"sdz"_s, {u"/"_s});
    make_sysfs(u"sdb"_s, u"devices/usb/sdb"_s);
    make_sysfs(u"sdb2"_s, u"devices/usb/sdb/sdb2"_s);
    write(u"devices/usb/sdb/sdb2/partition"_s, u"2"_s);
    make_sysfs(u"sdz"_s, u"devices/virtual/sdz"_s);
    const QDir top(sys->path());
    QVERIFY(top.mkpath(u"devices/virtual/sdz/slaves"_s));
    QVERIFY(QFile::link(top.filePath(u"devices/usb/sdb/sdb2"_s), top.filePath(u"devices/virtual/sdz/slaves/sdb2"_s)));
    QCOMPARE(start(), QList<Drive>());
}

void DrivesTest::a_disk_in_fstab() {
    const auto fstab = [](const QByteArray& dir, const QByteArray& type) {
        return QVariant::fromValue(QList{
            ConfigurationLine{u"fstab"_s, {{u"dir"_s, QByteArray(dir + '\0')}, {u"type"_s, QByteArray(type + '\0')}}}});
    };
    fake->add_stick(u"sdb"_s);
    fake->property(block_path(u"sdb1"_s), udisks::block, "Configuration") = fstab("/boot", "vfat");
    fake->add_stick(u"sdc"_s);
    fake->property(block_path(u"sdc1"_s), udisks::block, "Configuration") = fstab("none", "swap");
    fake->add_stick(u"sdd"_s);
    fake->property(block_path(u"sdd1"_s), udisks::block, "Configuration") = fstab("/media/usb", "auto");
    fake->add_stick(u"sde"_s);
    fake->objects[QDBusObjectPath(block_path(u"sde1"_s))][QLatin1StringView(udisks::swap)] = {{u"Active"_s, true}};
    QCOMPARE(start_with_one().device, u"/dev/sdd1"_s);
}

void DrivesTest::states_data() {
    QTest::addColumn<QString>("table");
    QTest::addColumn<QString>("file_system");
    QTest::addColumn<QVariantMap>("partition");
    QTest::addColumn<QVariantMap>("block");
    QTest::addColumn<DriveState>("state");
    QTest::addColumn<DriveReason>("reason");
    const auto row = [](const char* name, const char* table, const char* file_system, const QVariantMap& partition,
                        const QVariantMap& block, DriveState state, DriveReason reason) {
        QTest::newRow(name) << QString::fromLatin1(table) << QString::fromLatin1(file_system) << partition << block
                            << state << reason;
    };
    const auto flags = [](quint64 value) { return QVariantMap{{u"Flags"_s, QVariant::fromValue(value)}}; };
    const auto type = [](const char* value) { return QVariantMap{{u"Type"_s, QString::fromLatin1(value)}}; };
    constexpr auto locked = DriveState::locked;
    row("FAT", "dos", "vfat", {}, {}, DriveState::usable, DriveReason::none);
    row("exFAT", "dos", "exfat", {}, {}, DriveState::usable, DriveReason::none);
    row("FAT in a GPT table", "gpt", "vfat", {}, {}, DriveState::usable, DriveReason::none);
    row("ISO image", "dos", "iso9660", {}, {}, locked, DriveReason::boot_image);
    row("EFI in GPT", "gpt", "vfat", type("C12A7328-F81F-11D2-BA4B-00A0C93EC93B"), {}, locked, DriveReason::boot_partition);
    row("EFI in MBR", "dos", "vfat", type("0xef"), {}, locked, DriveReason::boot_partition);
    row("XBOOTLDR in GPT", "gpt", "vfat", type("bc13c2ff-59e6-4262-a352-b275fd6f7172"), {}, locked, DriveReason::boot_partition);
    row("XBOOTLDR in MBR", "dos", "vfat", type("0xea"), {}, locked, DriveReason::boot_partition);
    row("BIOS boot in GPT", "gpt", "", type("21686148-6449-6e6f-744e-656564454649"), {}, locked, DriveReason::boot_partition);
    row("plain type in MBR", "dos", "vfat", type("0x0c"), {}, DriveState::usable, DriveReason::none);
    row("plain type in GPT", "gpt", "exfat", type("ebd0a0a2-b9e5-4433-87c0-68b6b72699c7"), {}, DriveState::usable,
        DriveReason::none);
    row("NTFS", "dos", "ntfs", {}, {}, locked, DriveReason::other_file_system);
    row("ext4", "gpt", "ext4", {}, {}, locked, DriveReason::other_file_system);
    row("nothing", "dos", "", {}, {}, locked, DriveReason::no_file_system);
    row("slider", "dos", "vfat", {}, {{u"ReadOnly"_s, true}}, locked, DriveReason::write_protected);
    row("slider on an ISO image", "dos", "iso9660", {}, {{u"ReadOnly"_s, true}}, locked, DriveReason::boot_image);
    row("active in MBR", "dos", "vfat", flags(active_in_mbr), {}, DriveState::warned, DriveReason::active_partition);
    row("active in GPT", "gpt", "vfat", flags(active_in_gpt), {}, DriveState::warned, DriveReason::active_partition);
    row("another flag in GPT", "gpt", "vfat", flags(active_in_mbr), {}, DriveState::usable, DriveReason::none);
    row("active EFI", "dos", "vfat", {{u"Type"_s, u"0xef"_s}, {u"Flags"_s, QVariant::fromValue(active_in_mbr)}}, {},
        locked, DriveReason::boot_partition);
}

void DrivesTest::states() {
    QFETCH(const QString, table);
    QFETCH(const QString, file_system);
    QFETCH(const QVariantMap, partition);
    QFETCH(const QVariantMap, block);
    QFETCH(const DriveState, state);
    QFETCH(const DriveReason, reason);
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s, stick_size, table);
    fake->add_partition(u"sdb1"_s, u"stick"_s, file_system, partition, block);
    const Drive drive = start_with_one();
    QCOMPARE(drive.state, state);
    QCOMPARE(drive.reason, reason);
    QCOMPARE(drive.file_system, file_system);
}

void DrivesTest::an_iso_image_on_the_whole_device_data() {
    QTest::addColumn<bool>("with_partition");
    QTest::newRow("alone") << false;
    QTest::newRow("a FAT partition beside it") << true;
}

// A written image shows its file system on the whole device, whatever its own table holds.
void DrivesTest::an_iso_image_on_the_whole_device() {
    QFETCH(const bool, with_partition);
    fake->add_drive(u"stick"_s);
    if (with_partition) {
        fake->add_disk(u"sdb"_s, u"stick"_s);
        fake->property(block_path(u"sdb"_s), udisks::block, "IdType") = u"iso9660"_s;
        fake->add_partition(u"sdb1"_s, u"stick"_s, u"vfat"_s);
    } else {
        fake->add_block(u"sdb"_s, u"stick"_s, stick_size, u"iso9660"_s);
    }
    const Drive drive = start_with_one();
    QCOMPARE(drive.state, DriveState::locked);
    QCOMPARE(drive.reason, DriveReason::boot_image);
}

void DrivesTest::read_only_once_mounted_data() {
    QTest::addColumn<QString>("line");
    QTest::addColumn<bool>("read_only");
    const auto* other = "1 0 8:1 / / ro - ext4 /dev/sda1 ro\n";
    QTest::newRow("the mount") << u"36 25 8:17 / /media/me/MY\\040STICK ro,nosuid shared:1 - vfat /dev/sdb1 rw,uid=1000"_s
                               << true;
    QTest::newRow("the file system, after an error")
        << u"36 25 8:17 / /media/me/MY\\040STICK rw,nosuid - vfat /dev/sdb1 ro,errors=remount-ro"_s << true;
    QTest::newRow("neither") << u"36 25 8:17 / /media/me/MY\\040STICK rw,nosuid - vfat /dev/sdb1 rw,errors=remount-ro"_s
                             << false;
    QTest::newRow("another") << QString::fromLatin1(other) << false;
    QTest::newRow("a writable one over it")
        << u"1 0 8:17 / /media/me/MY\\040STICK ro - vfat /dev/sdb1 ro\n2 1 8:17 / /media/me/MY\\040STICK rw - vfat /dev/sdb1 rw"_s
        << false;
}

void DrivesTest::read_only_once_mounted() {
    QFETCH(const QString, line);
    QFETCH(const bool, read_only);
    write(u"mountinfo"_s, line);
    fake->add_stick(u"sdb"_s);
    QCOMPARE(start_with_one().state, DriveState::usable);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/MY STICK"_s});
    fake->tell();
    QTRY_COMPARE(drives->list().first().mount_point, u"/media/me/MY STICK"_s);
    const Drive drive = drives->list().first();
    QCOMPARE(drive.state, read_only ? DriveState::locked : DriveState::usable);
    QCOMPARE(drive.reason, read_only ? DriveReason::mounted_read_only : DriveReason::none);
    const auto answer = mount(drive.id);
    QCOMPARE(answer.first, !read_only);
    QVERIFY(!read_only || answer.second == DriveError::locked);
}

void DrivesTest::details_of_a_stick() {
    fake->add_drive(u"stick"_s, {{u"Serial"_s, u"0123456789ABCDEF"_s}, {u"Revision"_s, u"1.00"_s}});
    fake->add_disk(u"sdb"_s, u"stick"_s, stick_size, u"dos"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, u"vfat"_s, {{u"Flags"_s, QVariant::fromValue(active_in_mbr)}},
                        {{u"IdLabel"_s, u"MUSIC"_s}, {u"IdVersion"_s, u"FAT32"_s}, {u"IdUUID"_s, u"1A2B-3C4D"_s}});
    fake->add_partition(u"sdb2"_s, u"stick"_s, u"ext4"_s, {{u"Type"_s, u"0x83"_s}});
    // The USB device with its port, as sysfs has them.
    const QString port = u"devices/usb1/1-1"_s;
    make_sysfs(u"sdb"_s, port + u"/1-1:1.0/host2/block/sdb"_s);
    write(port + u"/busnum"_s, u"1"_s);
    write(port + u"/speed"_s, QString::number(usb_2_speed));
    write(port + u"/version"_s, u" 2.10"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/MUSIC"_s});
    write(u"mountinfo"_s, u"36 25 8:17 / /media/me/MUSIC rw,nosuid,nodev - vfat /dev/sdb1 rw,uid=1000,errors=remount-ro"_s);
    const Drive drive = start_with_one();
    const auto found = drives->details(drive.id);
    QVERIFY(found);
    QCOMPARE(found->serial, u"0123456789ABCDEF"_s);
    QCOMPARE(found->revision, u"1.00"_s);
    QCOMPARE(found->connection, u"usb"_s);
    QCOMPARE(found->usb_speed, std::optional(usb_2_speed));
    QCOMPARE(found->usb_version, u"2.10"_s);
    QVERIFY(found->removable);
    QVERIFY(found->medium_removable);
    QCOMPARE(found->table, u"dos"_s);
    QCOMPARE(drive.volume_id, u"1A2B-3C4D"_s);
    QCOMPARE(found->version, u"FAT32"_s);
    // The mount's options first, then those of the file system that are new.
    QCOMPARE(found->mount_options, u"rw,nosuid,nodev,uid=1000,errors=remount-ro"_s);
    QCOMPARE(found->partitions.size(), 2);
    const PartitionInfo& first = found->partitions[0];
    QCOMPARE(first.number, 1);
    QCOMPARE(first.device, u"/dev/sdb1"_s);
    QCOMPARE(first.offset, partition_offset);
    QCOMPARE(first.size, stick_size / 2);
    QCOMPARE(first.type, u"0x0c"_s);
    QCOMPARE(first.label, u"MUSIC"_s);
    QCOMPARE(first.file_system, u"vfat"_s);
    QCOMPARE(first.version, u"FAT32"_s);
    QVERIFY(first.active);
    QVERIFY(first.holds_files);
    const PartitionInfo& second = found->partitions[1];
    QCOMPARE(second.type, u"0x83"_s);
    QVERIFY(!second.active);
    QVERIFY(!second.holds_files);
}

void DrivesTest::details_of_a_drive_without_a_table() {
    fake->add_drive(u"stick"_s);
    fake->add_block(u"sdb"_s, u"stick"_s, stick_size, u"vfat"_s);
    const Drive drive = start_with_one();
    const auto found = drives->details(drive.id);
    QVERIFY(found);
    QCOMPARE(found->table, QString());
    QVERIFY(found->partitions.isEmpty());
    QCOMPARE(found->mount_options, QString());
}

void DrivesTest::details_of_a_stick_not_on_usb_sysfs() {
    fake->add_stick(u"sdb"_s);
    const Drive drive = start_with_one();
    const auto found = drives->details(drive.id);
    QVERIFY(found);
    QVERIFY(!found->usb_speed);
    QCOMPARE(found->usb_version, QString());
    QVERIFY(!drives->details(u"nobody"_s));
}

void DrivesTest::details_follow_the_list() {
    fake->add_stick(u"sdb"_s);
    const Drive drive = start_with_one();
    QCOMPARE(drives->details(drive.id)->mount_options, QString());
    fake->set_mounted(u"sdb1"_s, {u"/media/me/MY STICK"_s});
    write(u"mountinfo"_s, u"36 25 8:17 / /media/me/MY\\040STICK rw,nosuid - vfat /dev/sdb1 rw"_s);
    fake->tell();
    QTRY_COMPARE(drives->details(drive.id)->mount_options, u"rw,nosuid"_s);
}

void DrivesTest::the_usable_partition_among_several() {
    add_stick_of_many_parts();
    const Drive drive = start_with_one();
    QCOMPARE(drive.device, u"/dev/sdb2"_s);
    QCOMPARE(drive.label, u"MUSIC"_s);
    QCOMPARE(drive.file_system, u"exfat"_s);
    QCOMPARE(drive.partitions, 4);
    QCOMPARE(drive.other_parts, 3);
    QCOMPARE(drive.state, DriveState::usable);
}

void DrivesTest::an_empty_part_beside_the_files() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, QString());
    fake->add_partition(u"sdb2"_s, u"stick"_s, u"exfat"_s);
    const Drive drive = start_with_one();
    QCOMPARE(drive.partitions, 2);
    QCOMPARE(drive.other_parts, 1);
    QCOMPARE(drive.state, DriveState::usable);
}

void DrivesTest::a_boot_partition_beside_the_files() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, u"exfat"_s);
    fake->add_partition(u"sdb2"_s, u"stick"_s, u"vfat"_s, {{u"Type"_s, u"0xef"_s}});
    const Drive drive = start_with_one();
    QCOMPARE(drive.state, DriveState::locked);
    QCOMPARE(drive.reason, DriveReason::boot_partition);
}

void DrivesTest::a_drive_without_a_partition_table() {
    fake->add_drive(u"stick"_s);
    fake->add_block(u"sdb"_s, u"stick"_s, stick_size, u"vfat"_s);
    const Drive drive = start_with_one();
    QCOMPARE(drive.device, u"/dev/sdb"_s);
    QCOMPARE(drive.partitions, 0);
    QCOMPARE(drive.other_parts, 0);
    QCOMPARE(drive.state, DriveState::usable);
}

void DrivesTest::an_encrypted_drive() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, u"crypto_LUKS"_s);
    fake->add_block(u"sdz"_s, QString(), stick_size, u"vfat"_s,
                    {{u"CryptoBackingDevice"_s, QVariant::fromValue(QDBusObjectPath(block_path(u"sdb1"_s)))}});
    const Drive drive = start_with_one();
    QCOMPARE(drive.state, DriveState::locked);
    QCOMPARE(drive.reason, DriveReason::other_file_system);
    QCOMPARE(drive.file_system, u"crypto_LUKS"_s);
}

void DrivesTest::an_extended_partition_does_not_count() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, QString(), {{u"IsContainer"_s, true}, {u"Type"_s, u"0x05"_s}});
    fake->add_partition(u"sdb5"_s, u"stick"_s, u"vfat"_s);
    const Drive drive = start_with_one();
    QCOMPARE(drive.partitions, 1);
    QCOMPARE(drive.device, u"/dev/sdb5"_s);
}

void DrivesTest::another_card_gets_another_id() {
    fake->add_stick(u"sdb"_s);
    const Drive before = start_with_one();
    fake->property(drive_path(u"stick_sdb"_s), udisks::drive, "TimeMediaDetected") =
        QVariant::fromValue(plugged_in_at + card_later);
    const QSignalSpy changed(drives.get(), &Drives::changed);
    fake->tell();
    QTRY_COMPARE(changed.size(), 1);
    QCOMPARE_NE(drives->list().first().id, before.id);
}

void DrivesTest::two_sticks_taken_for_one_drive() {
    add_twins();
    const auto list = start();
    QCOMPARE(list.size(), 2);
    const Drive& first = list.first();
    const Drive& second = list.last();
    QCOMPARE(first.device, u"/dev/sdb1"_s);
    QCOMPARE(second.device, u"/dev/sdc1"_s);
    QCOMPARE_NE(first.id, second.id);
    // The other one stays open and keeps its power.
    QVERIFY(eject(first.id).first);
    QCOMPARE(fake->calls, QStringList{u"Unmount sdb1"_s});
    QCOMPARE(drives->list().last().mount_point, second.mount_point);
    // Taken out, the first one is not found in the place of the second.
    remove_disk(u"sdb"_s);
    fake->tell();
    QTRY_COMPARE(drives->list().size(), 1);
    QCOMPARE(drives->list().first().id, second.id);
    QCOMPARE(mount(first.id), std::pair(false, DriveError::gone));
}

void DrivesTest::a_system_disk_taken_for_one_drive_with_a_stick() {
    add_twins();
    fake->set_mounted(u"sdc1"_s, {u"/"_s});
    fake->add_stick(u"sdd"_s);
    QCOMPARE(start_with_one().device, u"/dev/sdd1"_s);
}

void DrivesTest::in_the_order_plugged_in() {
    fake->add_stick(u"sdc"_s);
    fake->add_stick(u"sdb"_s, {{u"TimeMediaDetected"_s, QVariant::fromValue(plugged_in_at + 1)}});
    const auto list = start();
    QCOMPARE(list.size(), 2);
    QCOMPARE(list[0].device, u"/dev/sdc1"_s);
    QCOMPARE(list[1].device, u"/dev/sdb1"_s);
    QCOMPARE_NE(list[0].id, list[1].id);
}

void DrivesTest::changes_are_told() {
    QCOMPARE(start(), QList<Drive>());
    const QSignalSpy changed(drives.get(), &Drives::changed);
    fake->add_stick(u"sdb"_s);
    fake->tell_added();
    QTRY_COMPARE(changed.size(), 1);
    QCOMPARE(drives->list().size(), 1);
    fake->remove_objects(fake->objects.keys());
    QTRY_COMPARE(changed.size(), 2);
    QCOMPARE(drives->list().size(), 0);
}

void DrivesTest::no_change_no_signal() {
    fake->add_stick(u"sdb"_s);
    start();
    const QSignalSpy changed(drives.get(), &Drives::changed);
    fake->tell();
    drives->refresh();
    QTest::qWait(no_more_signals_ms);
    QCOMPARE(changed.size(), 0);
}

void DrivesTest::refresh_reads_the_free_space() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    start();
    QTRY_COMPARE(drives->list().first().free_space, told(free_bytes));
    space = 1;
    const QSignalSpy changed(drives.get(), &Drives::changed);
    drives->refresh();
    QTRY_COMPARE(changed.size(), 1);
    QCOMPARE(drives->list().first().free_space, told(qint64{1}));
}

void DrivesTest::udisks_not_there_then_there() {
    server().unregisterService(service);
    fake->add_stick(u"sdb"_s);
    drives = std::make_unique<Drives>(sources());
    QCOMPARE(drives->service(), DriveService::starting);
    const QSignalSpy changed(drives.get(), &Drives::changed);
    QTRY_COMPARE(changed.size(), 1);
    QCOMPARE(drives->service(), DriveService::missing);
    QCOMPARE(mount(u"any"_s), std::pair(false, DriveError::no_service));
    QCOMPARE(eject(u"any"_s), std::pair(false, DriveError::no_service));
    start_service();
    QTRY_COMPARE(drives->service(), DriveService::ready);
    QCOMPARE(drives->list().size(), 1);
    server().unregisterService(service);
    QTRY_COMPARE(drives->service(), DriveService::missing);
    QCOMPARE(drives->list().size(), 0);
}

void DrivesTest::a_restart_of_udisks_keeps_the_same_drive_data() {
    QTest::addColumn<std::function<void()>>("meanwhile");
    QTest::addColumn<bool>("same");
    using Meanwhile = std::function<void()>;
    const auto block_changes = [this](const QString& name, const char* property, const QVariant& value) {
        return Meanwhile([this, name, property, value] { fake->property(block_path(name), udisks::block, property) = value; });
    };
    QTest::newRow("left in") << Meanwhile() << true;
    // Another card may have the same name, size and volume id: the kernel's number tells it all the same.
    QTest::newRow("a copy of it put in") << Meanwhile([this] { set_disk_sequence(disk_sequence + 1); }) << false;
    QTest::newRow("the kernel tells no number")
        << Meanwhile([this] { QVERIFY(QFile::remove(sys->filePath(u"devices/usb1/block/sdb/diskseq"_s))); }) << false;
    QTest::newRow("another volume id") << block_changes(u"sdb1"_s, "IdUUID", u"5678-ABCD"_s) << false;
    QTest::newRow("another size") << block_changes(u"sdb"_s, "Size", QVariant::fromValue(quint64{card_size})) << false;
    QTest::newRow("another file system") << block_changes(u"sdb1"_s, "IdType", u"exfat"_s) << false;
}

void DrivesTest::a_restart_of_udisks_keeps_the_same_drive() {
    QFETCH(const std::function<void()>, meanwhile);
    QFETCH(const bool, same);
    add_numbered_stick();
    const Drive before = start_with_one();
    restart_udisks(meanwhile);
    QCOMPARE(drives->list().size(), 1);
    QCOMPARE(drives->list().first().id == before.id, same);
    const auto [mounted, error] = mount(before.id);
    QCOMPARE(mounted, same);
    if (!same) {
        QCOMPARE(error, DriveError::gone);
        return;
    }
    QCOMPARE(drives->list().first().volume_id, u"1234-ABCD"_s);
    // However often.
    restart_udisks();
    QCOMPARE(drives->list().first().id, before.id);
    QVERIFY(eject(before.id).first);
}

void DrivesTest::a_drive_kept_over_a_restart_is_still_told_from_another() {
    add_numbered_stick();
    const Drive before = start_with_one();
    restart_udisks();
    QCOMPARE(drives->list().first().id, before.id);
    // Another card, while UDisks runs: its time alone tells it, as ever.
    give_new_times();
    QCOMPARE(mount(before.id), std::pair(false, DriveError::gone));
    QCOMPARE_NE(drives->list().first().id, before.id);
}

void DrivesTest::no_bus_at_all() {
    DriveSources none = sources();
    none.bus = QDBusConnection(u"never opened"_s);
    drives = std::make_unique<Drives>(none);
    QTRY_COMPARE(drives->service(), DriveService::missing);
    QCOMPARE(mount(u"any"_s), std::pair(false, DriveError::no_service));
}

void DrivesTest::mounting() {
    fake->add_stick(u"sdb"_s);
    const Drive drive = start_with_one();
    const QSignalSpy mounted(drives.get(), &Drives::mounted);
    QVERIFY(mount(drive.id).first);
    QCOMPARE(mounted.first(), QVariantList({drive.id, u"/media/me/sdb1"_s}));
    QCOMPARE(fake->calls, {u"Mount sdb1"_s});
    QCOMPARE(drives->list().first().mount_point, u"/media/me/sdb1"_s);
    QTRY_COMPARE(drives->list().first().free_space, told(free_bytes));
}

// Opened and renamed is the part that is shown.
void DrivesTest::the_part_with_the_files_is_not_the_first() {
    add_stick_of_many_parts();
    const Drive drive = start_with_one();
    QVERIFY(mount(drive.id).first);
    QVERIFY(rename(drives->list().first(), u"SONGS"_s).first);
    QCOMPARE(fake->calls, (QStringList{u"Mount sdb2"_s, u"Unmount sdb2"_s, u"SetLabel sdb2"_s}));
    QCOMPARE(drives->list().first().label, u"SONGS"_s);
}

void DrivesTest::mounting_one_of_another_user() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/other/STICK"_s});
    open_to_user = false;
    const Drive drive = start_with_one();
    QCOMPARE(mount(drive.id), std::pair(false, DriveError::other_user));
    QCOMPARE(fake->calls, QStringList());
}

// The path vanished before the write check (the stick unmounted or pulled meanwhile): no other user's mount. Left to
// the real check, a mount point that does not exist on this machine meets ENOENT.
void DrivesTest::mounting_one_whose_path_is_gone() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/gone-for-this-test/STICK"_s});
    DriveSources real = sources();
    real.open_to_user = {};
    drives = std::make_unique<Drives>(real);
    QTRY_COMPARE(drives->list().size(), 1);
    const QString id = drives->list().first().id;
    QCOMPARE(mount(id), std::pair(false, DriveError::failed));
}

void DrivesTest::mounting_a_mounted_one() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const Drive drive = start_with_one();
    const QSignalSpy mounted(drives.get(), &Drives::mounted);
    QVERIFY(mount(drive.id).first);
    QCOMPARE(mounted.first().at(1), QVariant(u"/media/me/STICK"_s));
    QCOMPARE(fake->calls, QStringList());
}

void DrivesTest::mounting_a_locked_one() {
    fake->add_stick(u"sdb"_s);
    fake->property(block_path(u"sdb1"_s), udisks::block, "IdType") = u"ntfs"_s;
    QCOMPARE(mount(start_with_one().id), std::pair(false, DriveError::locked));
    QCOMPARE(fake->calls, QStringList());
}

void DrivesTest::mounting_one_the_desktop_mounts_meanwhile() {
    fake->add_stick(u"sdb"_s);
    fake->errors[u"Mount sdb1"_s] = u"org.freedesktop.UDisks2.Error.AlreadyMounted"_s;
    fake->effects[u"Mount sdb1"_s] = [this] { fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s}); };
    const Drive drive = start_with_one();
    const QSignalSpy mounted(drives.get(), &Drives::mounted);
    QVERIFY(mount(drive.id).first);
    QCOMPARE(mounted.first().at(1), QVariant(u"/media/me/STICK"_s));
}

// As the kernel does with a damaged file system.
void DrivesTest::mounting_one_that_comes_read_only() {
    for (const auto& error : {QString(), u"org.freedesktop.UDisks2.Error.AlreadyMounted"_s}) {
        fake->add_stick(u"sdb"_s);
        if (!error.isEmpty()) {
            fake->errors[u"Mount sdb1"_s] = error;
        }
        fake->effects[u"Mount sdb1"_s] = [this] {
            fake->set_mounted(u"sdb1"_s, {u"/media/me/sdb1"_s});
            write(u"mountinfo"_s, u"36 25 8:17 / /media/me/sdb1 ro - vfat /dev/sdb1 ro"_s);
        };
        QCOMPARE(mount(start_with_one().id), std::pair(false, DriveError::locked));
        fake->errors.clear();
        write(u"mountinfo"_s, QString());
    }
}

// The fresh list decides, not the answer of Mount: its mount point may have moved or gone before the list was read.
void DrivesTest::mounting_one_unmounted_or_moved_meanwhile() {
    fake->add_stick(u"sdb"_s);
    fake->effects[u"Mount sdb1"_s] = [this] {
        // The fake sets /media/me/sdb1 after the effect, so the change comes after the answer.
        QTimer::singleShot(0, fake.get(), [this] { fake->set_mounted(u"sdb1"_s, {}); });
    };
    const Drive drive = start_with_one();
    QCOMPARE(mount(drive.id), std::pair(false, DriveError::failed));
    fake->effects[u"Mount sdb1"_s] = [this] {
        QTimer::singleShot(0, fake.get(), [this] { fake->set_mounted(u"sdb1"_s, {u"/media/me/moved"_s}); });
    };
    const QSignalSpy mounted(drives.get(), &Drives::mounted);
    QVERIFY(mount(drive.id).first);
    QCOMPARE(mounted.last().at(1), QVariant(u"/media/me/moved"_s));
}

void DrivesTest::pulled_out_while_mounting() {
    fake->add_stick(u"sdb"_s);
    fake->effects[u"Mount sdb1"_s] = [this] {
        QTimer::singleShot(0, fake.get(), [this] { fake->objects.clear(); });
    };
    QCOMPARE(mount(start_with_one().id), std::pair(false, DriveError::gone));
}

void DrivesTest::mounting_after_the_card_was_changed() {
    fake->add_stick(u"sdb"_s);
    const Drive drive = start_with_one();
    // Before any signal tells.
    fake->property(drive_path(u"stick_sdb"_s), udisks::drive, "TimeMediaDetected") =
        QVariant::fromValue(plugged_in_at + card_later);
    QCOMPARE(mount(drive.id), std::pair(false, DriveError::gone));
    QCOMPARE(eject(drive.id), std::pair(false, DriveError::gone));
    QCOMPARE(fake->calls, QStringList());
}

void add_error_rows() {
    QTest::addColumn<QString>("name");
    QTest::addColumn<DriveError>("meaning");
    const auto row = [](const char* name, DriveError meaning) {
        QTest::newRow(name) << QString::fromLatin1(name) << meaning;
    };
    row("org.freedesktop.UDisks2.Error.DeviceBusy", DriveError::busy);
    row("org.freedesktop.UDisks2.Error.NotAuthorized", DriveError::not_allowed);
    row("org.freedesktop.UDisks2.Error.NotAuthorizedCanObtain", DriveError::not_allowed);
    row("org.freedesktop.UDisks2.Error.NotAuthorizedDismissed", DriveError::cancelled);
    row("org.freedesktop.UDisks2.Error.MountedByOtherUser", DriveError::other_user);
    row("org.freedesktop.UDisks2.Error.AlreadyUnmounting", DriveError::busy);
    row("org.freedesktop.UDisks2.Error.Cancelled", DriveError::cancelled);
    row("org.freedesktop.UDisks2.Error.Timedout", DriveError::failed);
    row("org.freedesktop.DBus.Error.AccessDenied", DriveError::not_allowed);
    row("org.freedesktop.DBus.Error.UnknownMethod", DriveError::gone);
    row("org.freedesktop.DBus.Error.NoReply", DriveError::no_service);
    row("com.example.Surprise", DriveError::failed);
}

void DrivesTest::mounting_fails_data() {
    add_error_rows();
    QTest::newRow("damaged") << u"org.freedesktop.UDisks2.Error.Failed"_s << DriveError::damaged;
    QTest::newRow("not known to the kernel") << u"org.freedesktop.UDisks2.Error.Failed"_s << DriveError::no_driver;
}

void DrivesTest::mounting_fails() {
    QFETCH(const QString, name);
    QFETCH(const DriveError, meaning);
    fake->add_stick(u"sdb"_s);
    fake->errors[u"Mount sdb1"_s] = name;
    if (meaning == DriveError::no_driver) {
        // Its module went away with an update of the system; exFAT's is loaded.
        write(u"filesystems"_s, u"nodev\tsysfs\n\text4\n\texfat"_s);
    }
    const Drive drive = start_with_one();
    QCOMPARE(mount(drive.id), std::pair(false, meaning));
    // And again: a failure ends the job.
    fake->errors.clear();
    QVERIFY(mount(drive.id).first);
}

void DrivesTest::mounting_twice_at_once() {
    fake->add_stick(u"sdb"_s);
    const Drive drive = start_with_one();
    const QSignalSpy mounted(drives.get(), &Drives::mounted);
    const QSignalSpy failed(drives.get(), &Drives::mount_failed);
    const QSignalSpy not_ejected(drives.get(), &Drives::eject_failed);
    drives->mount(drive.id);
    drives->mount(drive.id);
    drives->eject(drive.id);
    QTRY_COMPARE(mounted.size(), 1);
    QCOMPARE(failed.size(), 1);
    QCOMPARE(failed.first().at(1).value<DriveError>(), DriveError::busy);
    QCOMPARE(not_ejected.size(), 1);
    QCOMPARE(fake->calls, {u"Mount sdb1"_s});
}

// A GetManagedObjects answer that comes after the limit: the jobs that read first keep their callbacks for the next
// shown list, bounded, and end on a list as new as their call -- a mount is not failed, a pull is not missed.
void DrivesTest::a_job_while_the_list_is_answered_late() {
    fake->add_stick(u"sdb"_s);
    const Drive drive = start_with_one();
    // Fewer late answers than the library waits out.
    fake->late_objects = 2;
    const QSignalSpy mounted(drives.get(), &Drives::mounted);
    QVERIFY(mount(drive.id).first);
    QCOMPARE(mounted.first(), QVariantList({drive.id, u"/media/me/sdb1"_s}));
    QCOMPARE(fake->calls, {u"Mount sdb1"_s});
    QCOMPARE(drives->list().first().mount_point, u"/media/me/sdb1"_s);
    // A pull is not missed either: the answer of the eject's read comes late once, the next shown list tells.
    fake->late_objects = 1;
    fake->errors[u"Unmount sdb1"_s] = u"org.freedesktop.UDisks2.Error.Failed"_s;
    fake->effects[u"Unmount sdb1"_s] = [this] {
        QTimer::singleShot(0, fake.get(), [this] { fake->objects.clear(); });
    };
    QCOMPARE(eject(drive.id), std::pair(false, DriveError::gone));
}

QString row_name(const char* name, int late_lists) {
    return u"%1, %2 late lists"_s.arg(QLatin1StringView(name)).arg(late_lists);
}

// One row for each moment another drive takes the place unseen: before the job, or as UDisks gets the last of `calls`,
// which are all the job may send. Each with as many late lists as are waited for, and with twice as many.
void add_moment_rows(std::initializer_list<std::pair<const char*, QStringList>> moments) {
    QTest::addColumn<QStringList>("calls");
    QTest::addColumn<int>("late_lists");
    for (const auto& [name, calls] : moments) {
        for (const int late_lists : {late_until_given_up, 2 * late_until_given_up}) {
            QTest::newRow(qPrintable(row_name(name, late_lists))) << calls << late_lists;
        }
    }
}

// Past the lists that are waited for, the list is older than the job: nothing is mounted by it, and no mount point of
// it is handed out, as another drive may have taken the place.
void DrivesTest::mounting_while_the_list_stays_late_data() {
    add_moment_rows({{"before", {}}, {"after the mount", {u"Mount sdb1"_s}}});
}

void DrivesTest::mounting_while_the_list_stays_late() {
    QFETCH(const QStringList, calls);
    QFETCH(const int, late_lists);
    fake->add_stick(u"sdb"_s);
    const Drive drive = start_with_one();
    swap_unseen_on(calls.value(0), late_lists);
    QCOMPARE(mount(drive.id), std::pair(false, DriveError::no_service));
    QCOMPARE(fake->calls, calls);
    // And again: the failure ends the job, and the drive that is there now can be opened.
    fake->effects.clear();
    wait_for_the_other_drive();
    QVERIFY(mount(drives->list().first().id).first);
}

void DrivesTest::a_refused_mount_while_the_list_stays_late_data() {
    QTest::addColumn<QString>("name");
    QTest::newRow("mounted already") << u"org.freedesktop.UDisks2.Error.AlreadyMounted"_s;
    // What a damaged file system is told by.
    QTest::newRow("failed") << u"org.freedesktop.UDisks2.Error.Failed"_s;
}

// The desktop was faster, and the list has shown its mount already when the drive is swapped: that mount point is not
// handed out either, and the drive is not called damaged, which would offer to erase it.
void DrivesTest::a_refused_mount_while_the_list_stays_late() {
    QFETCH(const QString, name);
    fake->add_stick(u"sdb"_s);
    const Drive drive = start_with_one();
    fake->errors[u"Mount sdb1"_s] = name;
    bool shown = false;
    fake->effects[u"Mount sdb1"_s] = [this, &shown] {
        fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
        fake->tell();
        shown = QTest::qWaitFor([this] { return !drives->list().first().mount_point.isEmpty(); });
        swap_unseen(late_until_given_up);
    };
    QCOMPARE(mount(drive.id), std::pair(false, DriveError::no_service));
    QVERIFY(shown);
    QCOMPARE(fake->calls, {u"Mount sdb1"_s});
    wait_for_the_other_drive();
}

void DrivesTest::mounting_a_mounted_one_while_the_list_stays_late_data() {
    QTest::addColumn<bool>("answered_in_time");
    QTest::addColumn<int>("late_lists");
    for (const int late_lists : {late_until_given_up, 2 * late_until_given_up}) {
        QTest::newRow(qPrintable(row_name("write answer in time", late_lists))) << true << late_lists;
        QTest::newRow(qPrintable(row_name("write answer too late", late_lists))) << false << late_lists;
    }
}

// The drive is swapped while it is asked whether this user may write there: the old list's mount point is not handed
// out as the drive's.
void DrivesTest::mounting_a_mounted_one_while_the_list_stays_late() {
    QFETCH(const bool, answered_in_time);
    QFETCH(const int, late_lists);
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const auto answers = std::make_shared<QSemaphore>();
    DriveSources asked = sources();
    asked.open_to_user = [this, answers, answered_in_time, late_lists](const QString&) {
        // On the fake's own thread, which is not this one.
        QMetaObject::invokeMethod(
            fake.get(), [this, late_lists] { swap_unseen(late_lists); }, Qt::BlockingQueuedConnection);
        if (!answered_in_time) {
            answers->acquire();
        }
        return true;
    };
    asked.patience = answered_in_time ? answer_limit : write_answer_patience;
    drives = std::make_unique<Drives>(asked);
    QTRY_COMPARE(drives->list().size(), 1);
    QCOMPARE(mount(drives->list().first().id), std::pair(false, DriveError::no_service));
    QCOMPARE(fake->calls, QStringList());
    answers->release(many_answers);
    wait_for_the_other_drive();
}

void DrivesTest::a_mount_whose_answer_takes_too_long_data() {
    QTest::addColumn<std::optional<bool>>("answer");
    QTest::addColumn<DriveState>("state");
    QTest::addColumn<DriveReason>("reason");
    QTest::newRow("yes") << std::optional(true) << DriveState::usable << DriveReason::none;
    QTest::newRow("no") << std::optional(false) << DriveState::locked << DriveReason::mounted_read_only;
    QTest::newRow("unknown") << std::optional<bool>() << DriveState::locked << DriveReason::mounted_read_only;
}

// The answer whether this user may write takes past the limit: the mount is still reported mounted, not failed, and
// the drive is listed read-only until the answer comes, and after it unless it is yes.
void DrivesTest::a_mount_whose_answer_takes_too_long() {
    QFETCH(const std::optional<bool>, answer);
    QFETCH(const DriveState, state);
    QFETCH(const DriveReason, reason);
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const auto answers = std::make_shared<QSemaphore>();
    DriveSources slow = sources();
    slow.open_to_user = [answers, answer](const QString&) {
        answers->acquire();
        return answer;
    };
    slow.patience = short_patience;
    drives = std::make_unique<Drives>(slow);
    QTRY_COMPARE(drives->list().size(), 1);
    const QString id = drives->list().first().id;
    // Not failed: the drive is mounted, and only "may this user write" is unknown.
    QVERIFY(mount(id).first);
    QCOMPARE(drives->list().first().state, DriveState::locked);
    QCOMPARE(drives->list().first().reason, DriveReason::mounted_read_only);
    // The answer arrives: only a yes makes the drive usable again.
    answers->release();
    QTRY_COMPARE(drives->list().first().state, state);
    QTest::qWait(no_more_signals_ms);
    QCOMPARE(drives->list().first().state, state);
    QCOMPARE(drives->list().first().reason, reason);
    // A list read anew keeps it so.
    space = 1;
    drives->refresh();
    QTRY_COMPARE(drives->list().first().free_space, told(qint64{1}));
    QCOMPARE(drives->list().first().state, state);
    QCOMPARE(drives->list().first().reason, reason);
}

// Read-only per mountinfo, with the answer too late as well: still reported mounted, and the list shows the
// read-only state -- a timed-out answer does not hide it.
void DrivesTest::a_read_only_mount_whose_answer_takes_too_long() {
    fake->add_stick(u"sdb"_s);
    fake->errors[u"Mount sdb1"_s] = u"org.freedesktop.UDisks2.Error.AlreadyMounted"_s;
    fake->effects[u"Mount sdb1"_s] = [this] {
        fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
        write(u"mountinfo"_s, u"36 25 8:17 / /media/me/STICK ro - vfat /dev/sdb1 ro"_s);
    };
    const auto answers = std::make_shared<QSemaphore>();
    DriveSources slow = sources();
    slow.open_to_user = [answers](const QString&) {
        answers->acquire();
        return true;
    };
    slow.patience = short_patience;
    drives = std::make_unique<Drives>(slow);
    QTRY_COMPARE(drives->list().size(), 1);
    const QString id = drives->list().first().id;
    QVERIFY(mount(id).first);
    const Drive drive = drives->list().first();
    QCOMPARE(drive.mount_point, u"/media/me/STICK"_s);
    QCOMPARE(drive.state, DriveState::locked);
    QCOMPARE(drive.reason, DriveReason::mounted_read_only);
    // The yes lifts the mark of the missing answer, so what still locks the drive is mountinfo.
    answers->release(many_answers);
    QTest::qWait(no_more_signals_ms);
    QCOMPARE(drives->list().first().state, DriveState::locked);
    QCOMPARE(drives->list().first().reason, DriveReason::mounted_read_only);
}

// A drive only warned of is listed read-only too while the answer whether this user may write is still out, and back
// to warned once it comes.
void DrivesTest::a_warned_drive_whose_answer_takes_too_long() {
    fake->add_stick(u"sdb"_s);
    fake->add_partition(u"sdb2"_s, u"stick_sdb"_s, u"ext4"_s, {{u"Type"_s, u"0x83"_s}});
    fake->property(block_path(u"sdb1"_s), udisks::partition, "Flags") = QVariant::fromValue(active_in_mbr);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const auto answers = std::make_shared<QSemaphore>();
    DriveSources slow = sources();
    slow.open_to_user = [answers](const QString&) {
        answers->acquire();
        return true;
    };
    slow.patience = short_patience;
    drives = std::make_unique<Drives>(slow);
    QTRY_COMPARE(drives->list().size(), 1);
    QCOMPARE(drives->list().first().state, DriveState::warned);
    const QString id = drives->list().first().id;
    QVERIFY(mount(id).first);
    QCOMPARE(drives->list().first().state, DriveState::locked);
    QCOMPARE(drives->list().first().reason, DriveReason::mounted_read_only);
    answers->release(many_answers);
    QTRY_COMPARE(drives->list().first().state, DriveState::warned);
    QCOMPARE(drives->list().first().reason, DriveReason::active_partition);
}

// Remounted at another place while the answer is still out: the read-only mark is about the old mount and goes, and
// the late answer about it does not touch the new one.
void DrivesTest::a_remount_while_the_answer_is_out() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const auto answers = std::make_shared<QSemaphore>();
    DriveSources slow = sources();
    slow.open_to_user = [answers](const QString&) {
        answers->acquire();
        return true;
    };
    slow.patience = short_patience;
    drives = std::make_unique<Drives>(slow);
    QTRY_COMPARE(drives->list().size(), 1);
    const QString id = drives->list().first().id;
    QVERIFY(mount(id).first);
    QCOMPARE(drives->list().first().state, DriveState::locked);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/OTHER"_s});
    fake->tell();
    QTRY_COMPARE(drives->list().first().mount_point, u"/media/me/OTHER"_s);
    QCOMPARE(drives->list().first().state, DriveState::usable);
    QCOMPARE(drives->list().first().reason, DriveReason::none);
    // The answer about the old mount arrives: it changes nothing.
    answers->release();
    QTest::qWait(no_more_signals_ms);
    QCOMPARE(drives->list().first().mount_point, u"/media/me/OTHER"_s);
    QCOMPARE(drives->list().first().state, DriveState::usable);
}

void DrivesTest::ejecting() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    QVERIFY(eject(start_with_one().id).first);
    QCOMPARE(fake->calls, (QStringList{u"Unmount sdb1"_s, u"PowerOff stick_sdb"_s}));
    // Gone from the list with the power, and still told as ejected.
    QCOMPARE(drives->list(), QList<Drive>());
}

void DrivesTest::ejecting_every_part() {
    fake->add_stick(u"sdb"_s);
    fake->add_partition(u"sdb2"_s, u"stick_sdb"_s, u"ext4"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s, u"/mnt"_s});
    fake->set_mounted(u"sdb2"_s, {u"/media/me/LINUX"_s});
    fake->add_stick(u"sdc"_s);
    fake->set_mounted(u"sdc1"_s, {u"/media/me/OTHER"_s});
    QVERIFY(eject(start().first().id).first);
    QCOMPARE(fake->calls, (QStringList{u"Unmount sdb2"_s, u"Unmount sdb1"_s, u"Unmount sdb1"_s, u"PowerOff stick_sdb"_s}));
    QCOMPARE(fake->mounted(u"sdc1"_s), {u"/media/me/OTHER"_s});
}

void DrivesTest::ejecting_one_not_mounted() {
    fake->add_stick(u"sdb"_s);
    QVERIFY(eject(start_with_one().id).first);
    QCOMPARE(fake->calls, {u"PowerOff stick_sdb"_s});
}

// An unmount answered "not mounted" means the same as an unmount: another program unmounted the stick.
void DrivesTest::ejecting_one_unmounted_elsewhere() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->errors[u"Unmount sdb1"_s] = u"org.freedesktop.UDisks2.Error.NotMounted"_s;
    fake->effects[u"Unmount sdb1"_s] = [this] { fake->set_mounted(u"sdb1"_s, {}); };
    QVERIFY(eject(start_with_one().id).first);
    QCOMPARE(fake->calls, (QStringList{u"Unmount sdb1"_s, u"PowerOff stick_sdb"_s}));
    // Gone from the list with the power, and still told as ejected.
    QCOMPARE(drives->list(), QList<Drive>());
}

void DrivesTest::ejecting_a_locked_one() {
    fake->add_stick(u"sdb"_s);
    fake->property(block_path(u"sdb1"_s), udisks::block, "IdType") = u"ntfs"_s;
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    QVERIFY(eject(start_with_one().id).first);
    QCOMPARE(fake->calls, (QStringList{u"Unmount sdb1"_s, u"PowerOff stick_sdb"_s}));
}

void DrivesTest::ejecting_an_encrypted_one() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, u"crypto_LUKS"_s);
    fake->add_block(u"sdz"_s, QString(), stick_size, u"ext4"_s,
                    {{u"CryptoBackingDevice"_s, QVariant::fromValue(QDBusObjectPath(block_path(u"sdb1"_s)))}});
    fake->set_mounted(u"sdz"_s, {u"/media/me/SECRET"_s});
    fake->effects[u"Lock sdb1"_s] = [this] { fake->objects.remove(QDBusObjectPath(block_path(u"sdz"_s))); };
    QVERIFY(eject(start_with_one().id).first);
    QCOMPARE(fake->calls, (QStringList{u"Unmount sdz"_s, u"Lock sdb1"_s, u"PowerOff stick"_s}));
}

void DrivesTest::ejecting_without_power_off_data() {
    QTest::addColumn<QVariantMap>("drive");
    QTest::addColumn<QStringList>("calls");
    const QStringList ejected{u"Eject stick_sdb"_s};
    QTest::newRow("cannot") << QVariantMap{{u"CanPowerOff"_s, false}} << ejected;
    QTest::newRow("cannot at all") << QVariantMap{{u"CanPowerOff"_s, false}, {u"Ejectable"_s, false}} << QStringList();
    QTest::newRow("known card reader") << QVariantMap{{u"MediaCompatibility"_s, QStringList{u"flash_sd"_s}}} << ejected;
    QTest::newRow("reader by its name") << QVariantMap{{u"Model"_s, u"SD/MMC Card Reader"_s}} << ejected;
    QTest::newRow("reader by the late medium")
        << QVariantMap{{u"TimeMediaDetected"_s, QVariant::fromValue(plugged_in_at + card_later)}} << ejected;
    QTest::newRow("another slot, empty") << QVariantMap{{u"SiblingId"_s, u"reader"_s}} << ejected;
    QTest::newRow("a disk in a dock")
        << QVariantMap{{u"SiblingId"_s, u"reader"_s}, {u"MediaRemovable"_s, false}} << QStringList();
    QTest::newRow("a stick after all")
        << QVariantMap{{u"Model"_s, u"Card Stick"_s}, {u"Media"_s, u"thumb"_s}} << QStringList{u"PowerOff stick_sdb"_s};
}

void DrivesTest::ejecting_without_power_off() {
    QFETCH(const QVariantMap, drive);
    QFETCH(const QStringList, calls);
    fake->add_stick(u"sdb"_s, drive);
    fake->add_drive(u"slot"_s, {{u"SiblingId"_s, u"reader"_s}, {u"MediaAvailable"_s, false}});
    QVERIFY(eject(start_with_one().id).first);
    QCOMPARE(fake->calls, calls);
}

void DrivesTest::ejecting_without_asking_the_user_data() {
    QTest::addColumn<bool>("in_a_reader");
    QTest::addColumn<QStringList>("calls");
    QTest::newRow("a stick") << false << QStringList{u"Unmount sdz"_s, u"Lock sdb1"_s, u"PowerOff stick"_s};
    QTest::newRow("a card") << true << QStringList{u"Unmount sdz"_s, u"Lock sdb1"_s, u"Eject stick"_s};
}

// An opened encrypted part, so that every call an eject can make is made.
void DrivesTest::ejecting_without_asking_the_user() {
    QFETCH(const bool, in_a_reader);
    QFETCH(const QStringList, calls);
    fake->add_drive(u"stick"_s, {{u"CanPowerOff"_s, !in_a_reader}});
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, u"crypto_LUKS"_s);
    fake->add_block(u"sdz"_s, QString(), stick_size, u"ext4"_s,
                    {{u"CryptoBackingDevice"_s, QVariant::fromValue(QDBusObjectPath(block_path(u"sdb1"_s)))}});
    fake->set_mounted(u"sdz"_s, {u"/media/me/SECRET"_s});
    fake->effects[u"Lock sdb1"_s] = [this] { fake->objects.remove(QDBusObjectPath(block_path(u"sdz"_s))); };
    QVERIFY(eject(start_quietly().id).first);
    QCOMPARE(fake->calls, calls);
    QVERIFY(asked_for_no_password());
    for (const QString& call : calls) {
        QCOMPARE(qdbus_cast<QVariantMap>(fake->arguments[call].value(0)), no_question);
    }
}

void DrivesTest::a_port_nobody_can_reach() {
    fake->add_stick(u"sdb"_s);
    fake->add_stick(u"sdc"_s, {{u"MediaRemovable"_s, false}});
    fake->add_stick(u"sdd"_s);
    fake->add_stick(u"sde"_s, {{u"MediaRemovable"_s, false}});
    for (const auto& [name, port, removable] : {std::tuple{u"sdb"_s, u"devices/usb1/1-1"_s, u"fixed"_s},
                                                std::tuple{u"sdc"_s, u"devices/usb1/1-2"_s, u"fixed"_s},
                                                std::tuple{u"sdd"_s, u"devices/usb1/1-3"_s, u"unknown"_s},
                                                std::tuple{u"sde"_s, u"devices/usb1/1-4"_s, u"removable"_s}}) {
        const QString place = port + u"/host/block/"_s + name;
        make_sysfs(name, place);
        write(place + u"/removable"_s, u"1"_s);
        write(port + u"/busnum"_s, u"1"_s);
        write(port + u"/removable"_s, removable);
    }
    const auto list = start();
    QCOMPARE(list.size(), 3);
    for (const Drive& drive : list) {
        QVERIFY(eject(drive.id).first);
    }
    // The reader on the board keeps its power, the disk on the board is not listed.
    QCOMPARE(fake->calls, (QStringList{u"Eject stick_sdb"_s, u"PowerOff stick_sdd"_s, u"PowerOff stick_sde"_s}));
}

// The names of real readers in the hardware database (usb.ids) tell a reader that calls itself a stick or by no
// reader's name; a stick's record has no such name, or one that is no reader's.
void DrivesTest::a_reader_known_by_its_usb_id_data() {
    QTest::addColumn<QString>("model");
    QTest::addColumn<QString>("record");
    QTest::addColumn<DriveKind>("kind");
    QTest::addColumn<QStringList>("calls");
    const QStringList ejected{u"Eject stick_sdb"_s};
    const QStringList powered_off{u"PowerOff stick_sdb"_s};
    const auto named = [](const QString& name) { return u"E:ID_MODEL_FROM_DATABASE="_s + name + u"\n"_s; };
    const QString vendor_only = u"E:ID_VENDOR_FROM_DATABASE=Verbatim, Ltd\n"_s;
    QTest::newRow("SD Card Reader and Writer")
        << u"MassStorageClass"_s << vendor_only + named(u"SD Card Reader and Writer"_s) << DriveKind::card << ejected;
    QTest::newRow("no-name reader, SDXC and microSDXC CardReader")
        << u"USB Storage"_s << named(u"SDXC and microSDXC CardReader"_s) << DriveKind::card << ejected;
    QTest::newRow("in any case") << u"X"_s << named(u"USB 2.0 CARDREADER"_s) << DriveKind::card << ejected;
    QTest::newRow("a stick with no model in the database")
        << u"STORE N GO"_s << vendor_only << DriveKind::stick << powered_off;
    QTest::newRow("a stick with a model in the database")
        << u"STORE N GO"_s << vendor_only + named(u"Flash Drive"_s) << DriveKind::stick << powered_off;
    QTest::newRow("no record") << u"STORE N GO"_s << QString() << DriveKind::stick << powered_off;
}

void DrivesTest::a_reader_known_by_its_usb_id() {
    QFETCH(const QString, model);
    QFETCH(const QString, record);
    QFETCH(const DriveKind, kind);
    QFETCH(const QStringList, calls);
    fake->add_stick(u"sdb"_s, {{u"Model"_s, model}});
    // The USB device, its device node's number in `dev` and udev's record of that node.
    const QString port = u"devices/usb1/1-1"_s;
    make_sysfs(u"sdb"_s, port + u"/1-1:1.0/host2/block/sdb"_s);
    write(port + u"/busnum"_s, u"1"_s);
    write(port + u"/dev"_s, u"%1:%2"_s.arg(usb_device_major).arg(usb_device_minor));
    QVERIFY(QDir(sys->path()).mkpath(udev_folder));
    if (!record.isEmpty()) {
        write(u"%1/c%2:%3"_s.arg(udev_folder).arg(usb_device_major).arg(usb_device_minor), record);
    }
    const Drive drive = start_with_one();
    QCOMPARE(drive.kind, kind);
    QVERIFY(eject(drive.id).first);
    QCOMPARE(fake->calls, calls);
}

void DrivesTest::space_after_a_failed_eject() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const Drive drive = start_with_one();
    QTRY_COMPARE(drives->list().first().free_space, told(free_bytes));
    fake->errors[u"Unmount sdb1"_s] = u"org.freedesktop.UDisks2.Error.DeviceBusy"_s;
    fake->effects[u"Unmount sdb1"_s] = [this] { space = 1; };
    QCOMPARE(eject(drive.id), std::pair(false, DriveError::busy));
    QTRY_COMPARE(drives->list().first().free_space, told(qint64{1}));
}

// A drive remounted at the same place after a prepare shows no old free space until the new answer comes.
void DrivesTest::the_free_space_of_a_remounted_drive_is_asked_anew() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const auto asked = std::make_shared<QSemaphore>();
    const auto answers = std::make_shared<QSemaphore>();
    const auto asks = std::make_shared<std::atomic<int>>(0);
    DriveSources counting = sources();
    counting.space = [asks, asked, answers](const QString&) -> std::optional<FreeSpace> {
        asked->release();
        if (asks->fetch_add(1) > 0) {
            answers->acquire();
        }
        return told(free_bytes);
    };
    drives = std::make_unique<Drives>(counting);
    QTRY_COMPARE(drives->list().size(), 1);
    QTRY_COMPARE(drives->list().first().free_space, told(free_bytes));
    const Drive seen = drives->list().first();
    QVERIFY(prepare(seen).first);
    // Remounted at the same place, as a prepared drive is.
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->tell();
    QTRY_COMPARE(drives->list().first().mount_point, u"/media/me/STICK"_s);
    QTRY_VERIFY(asked->available() > 1);
    // The old free space is not shown while the new one is not answered.
    QCOMPARE(drives->list().first().free_space, std::nullopt);
    answers->release(many_answers);
    QTRY_COMPARE(drives->list().first().free_space, told(free_bytes));
}

void DrivesTest::deleted_while_a_drive_is_asked() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const auto asked = std::make_shared<QSemaphore>();
    const auto answers = std::make_shared<QSemaphore>();
    DriveSources slow = sources();
    slow.space = [asked, answers](const QString&) -> std::optional<FreeSpace> {
        asked->release();
        answers->acquire();
        throw std::runtime_error("surprise");
    };
    drives = std::make_unique<Drives>(slow);
    QTRY_VERIFY(asked->available() > 0);
    drives.reset();
    answers->release(many_answers);
    QTest::qWait(no_more_signals_ms);
}

void DrivesTest::a_dying_drive_answers_in_the_end() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const auto answers = std::make_shared<QSemaphore>();
    DriveSources dying = sources();
    dying.space = [answers](const QString&) -> std::optional<FreeSpace> {
        answers->acquire();
        return std::nullopt;
    };
    dying.open_to_user = [answers](const QString&) {
        answers->acquire();
        return true;
    };
    dying.patience = std::chrono::milliseconds(1);
    drives = std::make_unique<Drives>(dying);
    QTRY_COMPARE(drives->list().size(), 1);
    const QString id = drives->list().first().id;
    // No answer in time, but the stick is mounted: reported mounted, and listed read-only until the answer comes.
    QVERIFY(mount(id).first);
    QCOMPARE(drives->list().first().state, DriveState::locked);
    QCOMPARE(drives->list().first().reason, DriveReason::mounted_read_only);
    fake->errors[u"Unmount sdb1"_s] = u"org.freedesktop.UDisks2.Error.DeviceBusy"_s;
    QCOMPARE(eject(id), std::pair(false, DriveError::busy));
    fake->objects.clear();
    QCOMPARE(eject(id), std::pair(false, DriveError::gone));
    answers->release(many_answers);
}

// A question about a drive's free space keeps it in use, so its eject, prepare and rename wait; nothing else does.
void DrivesTest::ejecting_waits_for_the_space_asked() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/SLOW"_s});
    fake->add_stick(u"sdc"_s);
    fake->set_mounted(u"sdc1"_s, {u"/media/me/OTHER"_s});
    const auto asked = std::make_shared<QSemaphore>();
    const auto answers = std::make_shared<QSemaphore>();
    DriveSources slow = sources();
    slow.space = [asked, answers](const QString& mount_point) -> std::optional<FreeSpace> {
        if (mount_point == "/media/me/SLOW"_L1) {
            asked->release();
            answers->acquire();
        }
        return told(free_bytes);
    };
    drives = std::make_unique<Drives>(slow);
    QTRY_COMPARE(drives->list().size(), 2);
    QTRY_VERIFY(asked->available() > 0);
    const QSignalSpy ejected(drives.get(), &Drives::ejected);
    drives->eject(drives->list().first().id);
    QVERIFY(eject(drives->list().last().id).first);
    QCOMPARE(fake->calls, (QStringList{u"Unmount sdc1"_s, u"PowerOff stick_sdc"_s}));
    QCOMPARE(ejected.size(), 1);
    answers->release(many_answers);
    QTRY_COMPARE(ejected.size(), 2);
    QCOMPARE(fake->calls.last(), u"PowerOff stick_sdb"_s);
    // Not asked while it was being ejected.
    QCOMPARE(asked->available(), 1);
}

void DrivesTest::preparing_waits_for_the_space_asked() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, u"vfat"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/SLOW"_s});
    fake->add_stick(u"sdc"_s);
    fake->set_mounted(u"sdc1"_s, {u"/media/me/OTHER"_s});
    const auto asked = std::make_shared<QSemaphore>();
    const auto answers = std::make_shared<QSemaphore>();
    DriveSources slow = sources();
    slow.space = [asked, answers](const QString& mount_point) -> std::optional<FreeSpace> {
        if (mount_point == "/media/me/SLOW"_L1) {
            asked->release();
            answers->acquire();
        }
        return told(free_bytes);
    };
    drives = std::make_unique<Drives>(slow);
    QTRY_COMPARE(drives->list().size(), 2);
    QTRY_VERIFY(asked->available() > 0);
    const QSignalSpy prepared(drives.get(), &Drives::prepared);
    drives->prepare(drives->list().first(), {.label = u"NEW"_s});
    QVERIFY(eject(drives->list().last().id).first);
    QVERIFY(fake->calls.contains(u"PowerOff stick_sdc"_s));
    // Its own unmount waits for the answer.
    QVERIFY(!fake->calls.contains(u"Unmount sdb1"_s));
    QCOMPARE(prepared.size(), 0);
    answers->release(many_answers);
    QTRY_COMPARE(prepared.size(), 1);
    // Not asked again while it was being prepared.
    QCOMPARE(asked->available(), 1);
}

void DrivesTest::renaming_waits_for_the_space_asked() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, u"vfat"_s, {}, {{u"IdLabel"_s, u"OLD"_s}});
    fake->set_mounted(u"sdb1"_s, {u"/media/me/SLOW"_s});
    fake->add_stick(u"sdc"_s);
    fake->set_mounted(u"sdc1"_s, {u"/media/me/OTHER"_s});
    const auto asked = std::make_shared<QSemaphore>();
    const auto answers = std::make_shared<QSemaphore>();
    DriveSources slow = sources();
    slow.space = [asked, answers](const QString& mount_point) -> std::optional<FreeSpace> {
        if (mount_point == "/media/me/SLOW"_L1) {
            asked->release();
            answers->acquire();
        }
        return told(free_bytes);
    };
    drives = std::make_unique<Drives>(slow);
    QTRY_COMPARE(drives->list().size(), 2);
    QTRY_VERIFY(asked->available() > 0);
    const QSignalSpy renamed(drives.get(), &Drives::renamed);
    drives->rename(drives->list().first(), u"NEW"_s);
    QVERIFY(eject(drives->list().last().id).first);
    QVERIFY(fake->calls.contains(u"PowerOff stick_sdc"_s));
    // Its own unmount waits for the answer.
    QVERIFY(!fake->calls.contains(u"Unmount sdb1"_s));
    QCOMPARE(renamed.size(), 0);
    answers->release(many_answers);
    QTRY_COMPARE(renamed.size(), 1);
    // Not asked again while it was being renamed.
    QCOMPARE(asked->available(), 1);
}

void DrivesTest::ejecting_fails_data() {
    add_error_rows();
    QTest::newRow("failed") << u"org.freedesktop.UDisks2.Error.Failed"_s << DriveError::failed;
}

void DrivesTest::ejecting_fails() {
    QFETCH(const QString, name);
    QFETCH(const DriveError, meaning);
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->errors[u"Unmount sdb1"_s] = name;
    const Drive drive = start_with_one();
    QCOMPARE(eject(drive.id), std::pair(false, meaning));
    QCOMPARE(fake->calls, {u"Unmount sdb1"_s});
    fake->errors.clear();
    QVERIFY(eject(drive.id).first);
}

void DrivesTest::ejecting_with_the_last_call_failing_data() {
    QTest::addColumn<QString>("name");
    QTest::addColumn<bool>("reader");
    QTest::addColumn<bool>("safe");
    QTest::newRow("busy") << u"DeviceBusy"_s << false << false;
    QTest::newRow("power-off failed") << u"Failed"_s << false << false;
    QTest::newRow("no power-off there") << u"NotSupported"_s << false << true;
    QTest::newRow("power-off not allowed") << u"NotAuthorized"_s << false << true;
    QTest::newRow("reader busy") << u"DeviceBusy"_s << true << false;
    QTest::newRow("reader cannot eject") << u"Failed"_s << true << true;
}

void DrivesTest::ejecting_with_the_last_call_failing() {
    QFETCH(const QString, name);
    QFETCH(const bool, reader);
    QFETCH(const bool, safe);
    fake->add_stick(u"sdb"_s, {{u"CanPowerOff"_s, !reader}});
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->errors[reader ? u"Eject stick_sdb"_s : u"PowerOff stick_sdb"_s] = u"org.freedesktop.UDisks2.Error."_s + name;
    const auto answer = eject(start_with_one().id);
    QCOMPARE(answer.first, safe);
    if (!safe) {
        QCOMPARE(answer.second, name == "DeviceBusy"_L1 ? DriveError::busy : DriveError::failed);
    }
    QCOMPARE(fake->calls.size(), 2);
}

void DrivesTest::ejecting_one_the_system_uses_a_part_of() {
    add_stick_the_system_uses();
    QCOMPARE(eject(start_with_one().id), std::pair(false, DriveError::system_use));
    QCOMPARE(fake->calls, QStringList());
}

// A LUKS part with something of the system inside it: the cleartext's holders are checked before Lock, so it is told
// as system use, not as a failed Lock.
void DrivesTest::ejecting_an_encrypted_one_the_system_uses() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, u"crypto_LUKS"_s);
    fake->add_block(u"sdz"_s, QString(), stick_size, u"LVM2_member"_s,
                    {{u"CryptoBackingDevice"_s, QVariant::fromValue(QDBusObjectPath(block_path(u"sdb1"_s)))}});
    make_sysfs(u"sdz"_s, u"devices/virtual/sdz"_s);
    QVERIFY(QDir(sys->path()).mkpath(u"devices/virtual/sdz/holders/dm-0"_s));
    write(u"devices/virtual/sdz/holders/dm-0/dev"_s, system_holder);
    QCOMPARE(eject(start_with_one().id), std::pair(false, DriveError::system_use));
    QCOMPARE(fake->calls, QStringList());
}

// An opened encrypted part whose file system is no longer mounted: its own cleartext is the part's holder in sysfs,
// which is no system use, so the part is locked.
void DrivesTest::ejecting_an_encrypted_one_left_unmounted() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, u"crypto_LUKS"_s);
    fake->add_block(u"sdz"_s, QString(), stick_size, u"vfat"_s,
                    {{u"CryptoBackingDevice"_s, QVariant::fromValue(QDBusObjectPath(block_path(u"sdb1"_s)))}});
    make_sysfs(u"sdb1"_s, u"devices/virtual/sdb1"_s);
    make_sysfs(u"sdz"_s, u"devices/virtual/sdb1/holders/sdz"_s);
    // Lock closes the cleartext: gone from UDisks and from the part's holders.
    fake->effects[u"Lock sdb1"_s] = [this] {
        fake->objects.remove(QDBusObjectPath(block_path(u"sdz"_s)));
        QVERIFY(QDir(sys->filePath(u"devices/virtual/sdb1/holders/sdz"_s)).removeRecursively());
    };
    QVERIFY(eject(start_with_one().id).first);
    QCOMPARE(fake->calls, (QStringList{u"Lock sdb1"_s, u"PowerOff stick"_s}));
}

// The "may this user write there" answer keeps a dying drive in use too, so the eject waits for it as for the free
// space, and goes on without it only when the patience runs out.
void DrivesTest::ejecting_waits_for_the_write_answer_asked() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/SLOW"_s});
    const auto asked = std::make_shared<QSemaphore>();
    const auto answers = std::make_shared<QSemaphore>();
    DriveSources slow = sources();
    slow.open_to_user = [asked, answers](const QString&) -> std::optional<bool> {
        asked->release();
        answers->acquire();
        return true;
    };
    // Long enough that the eject's wait is still waiting when looked at, short enough for the mount to be reported.
    slow.patience = write_answer_patience;
    drives = std::make_unique<Drives>(slow);
    QTRY_COMPARE(drives->list().size(), 1);
    const QString id = drives->list().first().id;
    // No answer in time, but the stick is mounted: reported mounted, and the write answer is still out.
    QVERIFY(mount(id).first);
    QTRY_VERIFY(asked->available() > 0);
    const QSignalSpy ejected(drives.get(), &Drives::ejected);
    drives->eject(id);
    // The unmount waits for the answer.
    QTest::qWait(looked_while_waiting_ms);
    QVERIFY(!fake->calls.contains(u"Unmount sdb1"_s));
    QCOMPARE(ejected.size(), 0);
    answers->release(many_answers);
    QTRY_COMPARE(ejected.size(), 1);
    QVERIFY(fake->calls.contains(u"Unmount sdb1"_s));
}

void DrivesTest::ejecting_one_mounted_again_and_again() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->effects[u"Unmount sdb1"_s] = [this] { fake->set_mounted(u"sdb1"_s, {u"/mnt/a"_s, u"/mnt/b"_s}); };
    QCOMPARE(eject(start_with_one().id), std::pair(false, DriveError::busy));
    QVERIFY(!fake->calls.contains(u"PowerOff stick_sdb"_s));
}

void DrivesTest::ejecting_while_the_list_stays_late_data() {
    add_moment_rows({{"before", {}}, {"after the unmount", {u"Unmount sdb1"_s}}});
    // A UDisks that answers no list in time at all: the unmount is not sent again and again.
    QTest::newRow("no list in time") << QStringList{u"Unmount sdb1"_s} << many_answers;
}

// The old list still shows the drive mounted: another one in its place is not unmounted, nor the same one again.
void DrivesTest::ejecting_while_the_list_stays_late() {
    QFETCH(const QStringList, calls);
    QFETCH(const int, late_lists);
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s, u"/mnt"_s});
    const Drive drive = start_with_one();
    swap_unseen_on(calls.value(0), late_lists);
    QCOMPARE(eject(drive.id), std::pair(false, DriveError::no_service));
    QTest::qWait(no_more_signals_ms);
    QCOMPARE(fake->calls, calls);
    // And again: the failure ends the job, and the drive that is there now can be ejected.
    fake->effects.clear();
    fake->late_objects = std::min(fake->late_objects, late_until_given_up);
    wait_for_the_other_drive();
    QVERIFY(eject(drives->list().first().id).first);
}

void DrivesTest::ejecting_one_mounted_since_while_the_list_stays_late_data() {
    add_moment_rows({{"before", {}}});
}

// A drive that is neither powered off nor ejected is only unmounted: on an old list that shows it unmounted, it is not
// told safe to unplug.
void DrivesTest::ejecting_one_mounted_since_while_the_list_stays_late() {
    QFETCH(const int, late_lists);
    fake->add_stick(u"sdb"_s, {{u"CanPowerOff"_s, false}, {u"Ejectable"_s, false}});
    const Drive drive = start_with_one();
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->late_objects = late_lists;
    QCOMPARE(eject(drive.id), std::pair(false, DriveError::no_service));
    QCOMPARE(fake->calls, QStringList());
    QCOMPARE(fake->mounted(u"sdb1"_s), {u"/media/me/STICK"_s});
}

void DrivesTest::pulled_out_while_ejecting() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->errors[u"Unmount sdb1"_s] = u"org.freedesktop.UDisks2.Error.Failed"_s;
    fake->effects[u"Unmount sdb1"_s] = [this] { fake->objects.clear(); };
    QCOMPARE(eject(start_with_one().id), std::pair(false, DriveError::gone));
}

void DrivesTest::udisks_dies_while_ejecting() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->silent.insert(u"Unmount sdb1"_s);
    fake->effects[u"Unmount sdb1"_s] = [this] { fake->die(); };
    const Drive drive = start_with_one();
    QCOMPARE(eject(drive.id), std::pair(false, DriveError::no_service));
    QCOMPARE(drives->service(), DriveService::missing);
}

void DrivesTest::udisks_restarts_while_ejecting_data() {
    QTest::addColumn<bool>("known");
    QTest::addColumn<bool>("answered");
    QTest::addColumn<bool>("ejected");
    QTest::newRow("the same drive, no answer") << true << false << false;
    QTest::newRow("the same drive, unmounted before") << true << true << true;
    // It never left, so it is not told as taken out.
    QTest::newRow("not sure, no answer") << false << false << false;
    QTest::newRow("not sure, unmounted before") << false << true << false;
}

void DrivesTest::udisks_restarts_while_ejecting() {
    QFETCH(const bool, known);
    QFETCH(const bool, answered);
    QFETCH(const bool, ejected);
    add_numbered_stick();
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    if (!answered) {
        fake->errors[u"Unmount sdb1"_s] = u"org.freedesktop.DBus.Error.NoReply"_s;
    }
    fake->effects[u"Unmount sdb1"_s] = [this, known] {
        QVERIFY(server().unregisterService(service));
        give_new_times();
        if (!known) {
            QVERIFY(QFile::remove(sys->filePath(u"devices/usb1/block/sdb/diskseq"_s)));
        }
        start_service();
    };
    const Drive drive = start_with_one();
    const auto [well, error] = eject(drive.id);
    QCOMPARE(well, ejected);
    if (!ejected) {
        QCOMPARE(error, DriveError::no_service);
    }
    if (ejected) {
        // Powered off: gone from the list.
        QCOMPARE(drives->list(), QList<Drive>());
    } else {
        QCOMPARE(drives->list().size(), 1);
        QCOMPARE(drives->list().first().id == drive.id, known);
    }
    // Asked again, it is told by the list alone.
    if (!known) {
        QCOMPARE(eject(drive.id), std::pair(false, DriveError::gone));
    }
}

void DrivesTest::preparing_data() {
    QTest::addColumn<qint64>("size");
    QTest::addColumn<FileSystemKind>("kind");
    QTest::addColumn<QString>("label");
    QTest::addColumn<qulonglong>("partition_size");
    QTest::addColumn<QString>("partition_type");
    QTest::addColumn<QString>("file_system");
    constexpr qint64 small_card = 256LL * 1024 * 1024;
    constexpr qint64 large_disk = 4'000'000'000'000;
    constexpr qulonglong to_the_end = 0;
    constexpr qulonglong below_two_tebibytes = (2ULL << 40U) - (2ULL << 20U);
    const QString name = u"MUSIC"_s;
    QTest::newRow("FAT32") << stick_size << FileSystemKind::fat << name << to_the_end << u"0x0c"_s << u"vfat"_s;
    QTest::newRow("no name") << stick_size << FileSystemKind::fat << QString() << to_the_end << u"0x0c"_s << u"vfat"_s;
    QTest::newRow("exFAT") << stick_size << FileSystemKind::exfat << name << to_the_end << u"0x07"_s << u"exfat"_s;
    QTest::newRow("small") << small_card << FileSystemKind::fat << name << to_the_end << u"0x0e"_s << u"vfat"_s;
    QTest::newRow("large") << large_disk << FileSystemKind::fat << name << below_two_tebibytes << u"0x0c"_s << u"vfat"_s;
}

void DrivesTest::preparing() {
    QFETCH(const qint64, size);
    QFETCH(const FileSystemKind, kind);
    QFETCH(const QString, label);
    QFETCH(const qulonglong, partition_size);
    QFETCH(const QString, partition_type);
    QFETCH(const QString, file_system);
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s, size);
    fake->add_partition(u"sdb1"_s, u"stick"_s, u"vfat"_s);
    fake->add_partition(u"sdb2"_s, u"stick"_s, u"ext4"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->set_mounted(u"sdb2"_s, {u"/media/me/LINUX"_s});
    fake->add_stick(u"sdc"_s);
    fake->set_mounted(u"sdc1"_s, {u"/media/me/OTHER"_s});
    const Drive seen = start().first();
    QTRY_COMPARE(drives->list().first().free_space, told(free_bytes));
    QVERIFY(prepare(seen, {.file_system = kind, .label = label}).first);
    QCOMPARE(fake->calls, (QStringList{u"CanFormat Manager"_s, u"Unmount sdb2"_s, u"Unmount sdb1"_s, u"Format sdb1"_s,
                                       u"Format sdb"_s, u"CreatePartitionAndFormat sdb"_s}));
    QCOMPARE(fake->arguments[u"Format sdb1"_s].value(0), u"empty"_s);
    QCOMPARE(fake->arguments[u"CanFormat Manager"_s], (QVariantList{file_system}));
    const QVariantList table = fake->arguments[u"Format sdb"_s];
    QCOMPARE(table.value(0), u"dos"_s);
    QCOMPARE(qdbus_cast<QVariantMap>(table.value(table_options_argument)), QVariantMap());
    QVERIFY(fake->may_ask[u"Format sdb"_s]);
    const QVariantList partition = fake->arguments[u"CreatePartitionAndFormat sdb"_s];
    QCOMPARE(partition.value(start_argument).toULongLong(), static_cast<qulonglong>(partition_offset));
    QCOMPARE(partition.value(size_argument).toULongLong(), partition_size);
    QCOMPARE(partition.value(type_argument).toString(), partition_type);
    QCOMPARE(partition.value(name_argument).toString(), QString());
    QCOMPARE(partition.value(file_system_argument).toString(), file_system);
    QCOMPARE(qdbus_cast<QVariantMap>(partition.value(file_system_options_argument)),
             (label.isEmpty() ? QVariantMap() : QVariantMap{{u"label"_s, label}}));
    const Drive prepared = drives->list().first();
    QCOMPARE(prepared.id, seen.id);
    QCOMPARE(prepared.label, label);
    QCOMPARE(prepared.file_system, file_system);
    QCOMPARE(prepared.partitions, 1);
    QCOMPARE(prepared.state, DriveState::usable);
    QCOMPARE(fake->mounted(u"sdc1"_s), {u"/media/me/OTHER"_s});
    // It can be used right away.
    QVERIFY(mount(seen.id).first);
}

void DrivesTest::preparing_a_locked_one_data() {
    QTest::addColumn<QString>("file_system");
    QTest::addColumn<QString>("type");
    QTest::newRow("image") << u"iso9660"_s << u"0x0c"_s;
    QTest::newRow("boot partition") << u"vfat"_s << u"0xef"_s;
    QTest::newRow("other") << u"ext4"_s << u"0x83"_s;
    QTest::newRow("nothing") << QString() << u"0x0c"_s;
}

void DrivesTest::preparing_a_locked_one() {
    QFETCH(const QString, file_system);
    QFETCH(const QString, type);
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, file_system, {{u"Type"_s, type}});
    const Drive seen = start_with_one();
    QCOMPARE(seen.state, DriveState::locked);
    QVERIFY(prepare(seen).first);
    QCOMPARE(drives->list().first().state, DriveState::usable);
}

// As UDisks tells a Raspberry Pi's card: not locked, as its boot files are seen only once it is open.
void DrivesTest::a_marked_drive_with_a_second_part() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, u"vfat"_s, {{u"Flags"_s, QVariant::fromValue(active_in_mbr)}},
                        {{u"IdLabel"_s, u"system-boot"_s}});
    fake->add_partition(u"sdb2"_s, u"stick"_s, u"ext4"_s, {}, {{u"IdLabel"_s, u"writable"_s}});
    const Drive seen = start_with_one();
    QCOMPARE(seen.state, DriveState::warned);
    QCOMPARE(seen.reason, DriveReason::active_partition);
    QVERIFY(seen.marked_active);
    QCOMPARE(seen.label, u"system-boot"_s);
    QCOMPARE(seen.others, (QList<OtherPart>{{.label = u"writable"_s, .file_system = u"ext4"_s, .size = stick_size / 2}}));
    // Another second part is another drive to the user.
    fake->property(block_path(u"sdb2"_s), udisks::block, "IdLabel") = u"photos"_s;
    QCOMPARE(prepare(seen), std::pair(false, DriveError::changed));
    QCOMPARE(fake->calls, QStringList());
}

void DrivesTest::preparing_one_that_takes_no_writes() {
    fake->add_stick(u"sdb"_s);
    // The reason names something else.
    fake->property(block_path(u"sdb1"_s), udisks::block, "IdType") = u"iso9660"_s;
    fake->property(block_path(u"sdb"_s), udisks::block, "ReadOnly") = true;
    const Drive seen = start_with_one();
    QCOMPARE(seen.reason, DriveReason::boot_image);
    QVERIFY(seen.write_protected);
    QCOMPARE(prepare(seen), std::pair(false, DriveError::locked));
    QCOMPARE(fake->calls, QStringList());
}

// A loop device is listed as a stick, but never prepared nor renamed: it belongs to the administrator.
void DrivesTest::preparing_and_renaming_a_loop_device_are_refused() {
    fake->add_loop(u"loop0"_s, u"/var/tmp/image.img"_s);
    loop_devices = {u"/dev/loop0"_s};
    const Drive seen = start_with_one();
    QCOMPARE(seen.id, u"/dev/loop0@/var/tmp/image.img"_s);
    QCOMPARE(seen.state, DriveState::usable);
    QCOMPARE(prepare(seen), std::pair(false, DriveError::locked));
    QCOMPARE(rename(seen, u"MUSIC"_s), std::pair(false, DriveError::locked));
    QCOMPARE(fake->calls, QStringList());
}

void DrivesTest::preparing_one_that_is_not_as_it_was_seen_data() {
    QTest::addColumn<QString>("block");
    QTest::addColumn<QByteArray>("property");
    QTest::addColumn<QVariant>("value");
    QTest::newRow("name") << u"sdb1"_s << QByteArray("IdLabel") << QVariant(u"OTHER"_s);
    QTest::newRow("file system") << u"sdb1"_s << QByteArray("IdType") << QVariant(u"ext4"_s);
    QTest::newRow("size") << u"sdb"_s << QByteArray("Size") << QVariant::fromValue(quint64{stick_size / 2});
    QTest::newRow("model") << QString() << QByteArray("Model") << QVariant(u"OTHER"_s);
}

void DrivesTest::preparing_one_that_is_not_as_it_was_seen() {
    QFETCH(const QString, block);
    QFETCH(const QByteArray, property);
    QFETCH(const QVariant, value);
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const Drive seen = start_with_one();
    (block.isEmpty() ? fake->property(drive_path(u"stick_sdb"_s), udisks::drive, property.constData())
                     : fake->property(block_path(block), udisks::block, property.constData())) = value;
    QCOMPARE(prepare(seen), std::pair(false, DriveError::changed));
    QCOMPARE(fake->calls, QStringList());
}

void DrivesTest::preparing_one_changed_while_it_is_unmounted() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->effects[u"Unmount sdb1"_s] = [this] { fake->add_partition(u"sdb2"_s, u"stick_sdb"_s, u"ext4"_s); };
    QCOMPARE(prepare(start_with_one()), std::pair(false, DriveError::changed));
    QVERIFY(!erased_something());
}

void DrivesTest::preparing_one_made_to_start_a_computer_meanwhile() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const Drive seen = start_with_one();
    fake->effects[u"Unmount sdb1"_s] = [this] {
        fake->property(block_path(u"sdb1"_s), udisks::partition, "Type") = u"0xef"_s;
    };
    QCOMPARE(prepare(seen), std::pair(false, DriveError::changed));
    QVERIFY(!erased_something());
}

void DrivesTest::preparing_one_open_read_only_made_to_start_a_computer() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    write(u"mountinfo"_s, u"36 25 8:17 / /media/me/STICK ro - vfat /dev/sdb1 ro"_s);
    fake->effects[u"Unmount sdb1"_s] = [this] {
        fake->property(block_path(u"sdb1"_s), udisks::partition, "Type") = u"0xef"_s;
    };
    QCOMPARE(prepare(start_with_one()), std::pair(false, DriveError::changed));
    QVERIFY(!erased_something());
}

// Nothing readable anywhere: the whole device is the part shown, and its one partition is another one, as
// other_parts says too.
void DrivesTest::an_unreadable_part_beside_the_whole_device() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, QString());
    const Drive drive = start_with_one();
    QCOMPARE(drive.reason, DriveReason::no_file_system);
    QCOMPARE(drive.other_parts, 1);
    QCOMPARE(drive.others, (QList<OtherPart>{{.label = QString(), .file_system = QString(), .size = stick_size / 2}}));
}

// The whole device is the part shown here, so the one partition of the table is another one, and other_parts agrees
// with others.
void DrivesTest::a_part_beside_the_whole_device_shown() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, QString(), {{u"IsContainer"_s, false}, {u"Type"_s, u"0x06"_s}});
    fake->property(block_path(u"sdb"_s), udisks::block, "IdType") = u"vfat"_s;
    const Drive drive = start_with_one();
    QCOMPARE(drive.device, u"/dev/sdb"_s);
    QCOMPARE(drive.state, DriveState::usable);
    QCOMPARE(drive.other_parts, 1);
    QCOMPARE(drive.others, (QList<OtherPart>{{.label = QString(), .file_system = QString(), .size = stick_size / 2}}));
}

void DrivesTest::preparing_one_open_read_only() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    write(u"mountinfo"_s, u"36 25 8:17 / /media/me/STICK ro - vfat /dev/sdb1 ro"_s);
    const Drive seen = start_with_one();
    QCOMPARE(seen.reason, DriveReason::mounted_read_only);
    QVERIFY(prepare(seen).first);
}

void DrivesTest::udisks_dies_while_preparing() {
    fake->add_stick(u"sdb"_s);
    fake->effects[u"CreatePartitionAndFormat sdb"_s] = [this] { fake->die(); };
    fake->silent.insert(u"CreatePartitionAndFormat sdb"_s);
    const auto answer = prepare(start_with_one());
    QVERIFY(!answer.first);
    QCOMPARE(answer.second, DriveError::no_service);
}

void DrivesTest::preparing_after_the_card_was_changed() {
    fake->add_stick(u"sdb"_s);
    const Drive seen = start_with_one();
    fake->property(drive_path(u"stick_sdb"_s), udisks::drive, "TimeMediaDetected") =
        QVariant::fromValue(plugged_in_at + card_later);
    QCOMPARE(prepare(seen), std::pair(false, DriveError::gone));
    QCOMPARE(fake->calls, QStringList());
    // The job reads the list first, so the failed prepare has shown the other card already.
    const Drive other = drives->list().first();
    QCOMPARE(other.id, u"stick_sdb@%1@sdb"_s.arg(plugged_in_at + card_later));
    // It changes again while it is being prepared: the other card gets no partition.
    fake->effects[u"Format sdb"_s] = [this] {
        fake->property(drive_path(u"stick_sdb"_s), udisks::drive, "TimeMediaDetected") =
            QVariant::fromValue(plugged_in_at + (2 * card_later));
    };
    QCOMPARE(prepare(other), std::pair(false, DriveError::gone));
    QVERIFY(!fake->calls.contains(u"CreatePartitionAndFormat sdb"_s));
}

void DrivesTest::preparing_while_the_list_stays_late_data() {
    add_moment_rows({{"before", {}},
                     {"after the question for the tool", {u"CanFormat Manager"_s}},
                     {"after the unmount", {u"CanFormat Manager"_s, u"Unmount sdb1"_s}},
                     {"after the old file system went", {u"CanFormat Manager"_s, u"Format sdb1"_s}},
                     {"after the old table went", {u"CanFormat Manager"_s, u"Format sdb1"_s, u"Format sdb"_s}}});
}

// Compared with the old list, another drive in the place of the one the user saw looks unchanged: it is not erased.
void DrivesTest::preparing_while_the_list_stays_late() {
    QFETCH(const QStringList, calls);
    QFETCH(const int, late_lists);
    fake->add_stick(u"sdb"_s);
    if (calls.contains(u"Unmount sdb1"_s)) {
        fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    }
    const Drive seen = start_with_one();
    swap_unseen_on(calls.isEmpty() ? QString() : calls.last(), late_lists);
    // The old contents are promised to be there only while they are.
    const bool erased = calls.contains(u"Format sdb1"_s);
    QCOMPARE(prepare(seen), std::pair(false, erased ? DriveError::no_service : DriveError::untouched));
    QCOMPARE(fake->calls, calls);
    // And again: the failure ends the job, and the drive that is there now can be prepared.
    fake->effects.clear();
    wait_for_the_other_drive();
    QVERIFY(prepare(drives->list().first()).first);
}

void DrivesTest::preparing_a_drive_never_listed() {
    fake->add_stick(u"sdb"_s);
    Drive seen = start_with_one();
    fake->add_drive(u"internal"_s, {{u"ConnectionBus"_s, u"sata"_s}});
    fake->add_disk(u"sda"_s, u"internal"_s);
    fake->add_partition(u"sda1"_s, u"internal"_s, u"vfat"_s);
    seen.id.replace(u"stick_sdb"_s, u"internal"_s);
    QCOMPARE(prepare(seen), std::pair(false, DriveError::gone));
    // Mounted as a part of the system since.
    fake->set_mounted(u"sdb1"_s, {u"/boot/efi"_s});
    QCOMPARE(prepare(drives->list().first()), std::pair(false, DriveError::gone));
    QCOMPARE(fake->calls, QStringList());
}

void DrivesTest::preparing_without_the_tool() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->missing_tool = u"mkfs.exfat"_s;
    QCOMPARE(prepare(start_with_one(), {.file_system = FileSystemKind::exfat, .label = {}}),
             std::pair(false, DriveError::no_tool));
    QCOMPARE(fake->calls, {u"CanFormat Manager"_s});
}

void DrivesTest::preparing_one_in_use() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->errors[u"Unmount sdb1"_s] = u"org.freedesktop.UDisks2.Error.DeviceBusy"_s;
    const Drive seen = start_with_one();
    QCOMPARE(prepare(seen), std::pair(false, DriveError::busy));
    for (const auto& call : {u"Unmount sdb1"_s, u"CanFormat Manager"_s}) {
        fake->errors = {{call, u"org.freedesktop.UDisks2.Error.Failed"_s}};
        QCOMPARE(prepare(seen), std::pair(false, DriveError::untouched));
    }
    QVERIFY(!erased_something());
    fake->errors.clear();
    QVERIFY(prepare(seen).first);
}

void DrivesTest::preparing_one_the_system_uses_a_part_of() {
    add_stick_the_system_uses();
    QCOMPARE(prepare(start_with_one()), std::pair(false, DriveError::system_use));
    QCOMPARE(fake->calls, QStringList{u"CanFormat Manager"_s});
}

void DrivesTest::preparing_fails_before_anything_is_lost_data() {
    add_error_rows();
    QTest::newRow("failed") << u"org.freedesktop.UDisks2.Error.Failed"_s << DriveError::failed;
}

void DrivesTest::preparing_fails_before_anything_is_lost() {
    QFETCH(const QString, name);
    QFETCH(const DriveError, meaning);
    fake->add_stick(u"sdb"_s);
    fake->wipe(u"sdb1"_s);
    fake->errors[u"Format sdb"_s] = name;
    const Drive seen = start_with_one();
    QCOMPARE(prepare(seen), std::pair(false, meaning));
    QCOMPARE(fake->calls, (QStringList{u"CanFormat Manager"_s, u"Format sdb"_s}));
    fake->errors.clear();
    QVERIFY(prepare(seen).first);
}

void DrivesTest::the_old_file_system_is_not_wiped_data() {
    preparing_fails_before_anything_is_lost_data();
}

// Refused, nothing is erased; a wipe that UDisks calls failed does not hold the prepare back.
void DrivesTest::the_old_file_system_is_not_wiped() {
    QFETCH(const QString, name);
    QFETCH(const DriveError, meaning);
    fake->add_stick(u"sdb"_s);
    fake->errors[u"Format sdb1"_s] = name;
    const Drive seen = start_with_one();
    if (meaning == DriveError::failed) {
        fake->effects[u"Format sdb1"_s] = [this] { fake->wipe(u"sdb1"_s); };
        QVERIFY(prepare(seen).first);
        return;
    }
    QCOMPARE(prepare(seen), std::pair(false, meaning));
    QCOMPARE(fake->calls, (QStringList{u"CanFormat Manager"_s, u"Format sdb1"_s}));
    fake->errors.clear();
    QVERIFY(prepare(seen).first);
}

void DrivesTest::the_new_table_fails_after_the_old_file_system_went_data() {
    preparing_fails_before_anything_is_lost_data();
}

// No error then promises that nothing was erased.
void DrivesTest::the_new_table_fails_after_the_old_file_system_went() {
    QFETCH(const QString, name);
    QFETCH(const DriveError, meaning);
    fake->add_stick(u"sdb"_s);
    fake->errors[u"Format sdb"_s] = name;
    const bool stays = meaning == DriveError::gone || meaning == DriveError::no_service;
    QCOMPARE(prepare(start_with_one()), std::pair(false, stays ? meaning : DriveError::failed));
    QCOMPARE(fake->calls, (QStringList{u"CanFormat Manager"_s, u"Format sdb1"_s, u"Format sdb"_s}));
}

// Without the kernel's number too: the wiped card shows no file system there.
void DrivesTest::another_card_after_the_old_file_system_went() {
    fake->add_stick(u"sdb"_s);
    const Drive seen = start_with_one();
    QCOMPARE(seen.disk_sequence, std::nullopt);
    fake->effects[u"Format sdb1"_s] = [this] {
        // Once the call is answered.
        QTimer::singleShot(0, fake.get(), [this] { fake->add_partition(u"sdb1"_s, u"stick_sdb"_s, u"vfat"_s); });
    };
    QCOMPARE(prepare(seen), std::pair(false, DriveError::gone));
    QCOMPARE(fake->calls, (QStringList{u"CanFormat Manager"_s, u"Format sdb1"_s}));
}

// UDisks' partition is made before it is wiped, so the desktop opens an old file system that starts at the same place,
// and the new one fails as the partition is in use (seen on Debian 13 with GNOME).
void DrivesTest::the_desktop_opens_the_new_partition_at_once_data() {
    QTest::addColumn<QString>("file_system");
    QTest::addColumn<quint64>("start");
    constexpr quint64 elsewhere = 4 * partition_offset;
    QTest::newRow("exFAT") << u"exfat"_s << quint64{partition_offset};
    QTest::newRow("FAT32") << u"vfat"_s << quint64{partition_offset};
    QTest::newRow("ext4") << u"ext4"_s << quint64{partition_offset};
    QTest::newRow("another start") << u"exfat"_s << elsewhere;
    QTest::newRow("no file system") << QString() << quint64{partition_offset};
}

void DrivesTest::the_desktop_opens_the_new_partition_at_once() {
    QFETCH(const QString, file_system);
    QFETCH(const quint64, start);
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, file_system, {{u"Offset"_s, QVariant::fromValue(start)}});
    QVERIFY(prepare(start_with_one(), {.file_system = FileSystemKind::exfat, .label = u"PLAYER"_s}).first);
    const bool shows_through = start == partition_offset && !file_system.isEmpty();
    QCOMPARE(fake->calls.contains(u"Format sdb1"_s), shows_through);
    QCOMPARE(drives->list().first().label, u"PLAYER"_s);
}

void DrivesTest::preparing_fails_after_the_old_contents_went() {
    fake->add_stick(u"sdb"_s);
    const Drive seen = start_with_one();
    for (const auto& error : {u"Failed"_s, u"NotAuthorizedDismissed"_s, u"DeviceBusy"_s}) {
        fake->errors[u"CreatePartitionAndFormat sdb"_s] = u"org.freedesktop.UDisks2.Error."_s + error;
        QCOMPARE(prepare(drives->list().first()), std::pair(false, DriveError::failed));
        QCOMPARE(drives->list().first().reason, DriveReason::no_file_system);
    }
    fake->errors.clear();
    // Once more, from what was left.
    QCOMPARE(prepare(seen), std::pair(false, DriveError::changed));
    QVERIFY(prepare(drives->list().first()).first);
}

void DrivesTest::pulled_out_while_preparing() {
    fake->add_stick(u"sdb"_s);
    fake->effects[u"CreatePartitionAndFormat sdb"_s] = [this] { fake->objects.clear(); };
    fake->errors[u"CreatePartitionAndFormat sdb"_s] = u"org.freedesktop.UDisks2.Error.Failed"_s;
    QCOMPARE(prepare(start_with_one()), std::pair(false, DriveError::gone));
}

void DrivesTest::the_other_of_two_sticks_is_not_prepared() {
    add_twins();
    const Drive seen = start().first();
    fake->effects[u"Format sdb"_s] = [this] { remove_disk(u"sdb"_s); };
    fake->errors[u"Format sdb"_s] = u"org.freedesktop.UDisks2.Error.Failed"_s;
    QCOMPARE(prepare(seen), std::pair(false, DriveError::gone));
    // The same when UDisks has erased it before it went.
    fake->objects.clear();
    fake->calls.clear();
    fake->errors.clear();
    add_twins();
    fake->effects[u"Format sdb"_s] = [this] {
        // Once the call is answered.
        QTimer::singleShot(0, fake.get(), [this] { remove_disk(u"sdb"_s); });
    };
    QCOMPARE(prepare(start().first()), std::pair(false, DriveError::gone));
    QCOMPARE(fake->calls.last(), u"Format sdb"_s);
}

// Whatever is done to the second one, the first stays as it is, open.
void DrivesTest::the_second_of_two_sticks_taken_for_one_drive() {
    add_twins();
    const QString id = start().last().id;
    QVERIFY(rename(drives->list().last(), u"MUSIC"_s).first);
    QCOMPARE(fake->calls, (QStringList{u"Unmount sdc1"_s, u"SetLabel sdc1"_s}));
    QVERIFY(mount(id).first);
    fake->calls.clear();
    QVERIFY(prepare(drives->list().last()).first);
    QCOMPARE(fake->calls, (QStringList{u"CanFormat Manager"_s, u"Unmount sdc1"_s, u"Format sdc1"_s,
                                       u"Format sdc"_s, u"CreatePartitionAndFormat sdc"_s}));
    QVERIFY(mount(id).first);
    fake->calls.clear();
    QVERIFY(eject(id).first);
    QCOMPARE(fake->calls, QStringList{u"Unmount sdc1"_s});
    QCOMPARE(fake->mounted(u"sdb1"_s), {u"/media/me/sdb"_s});
}

void DrivesTest::preparing_without_asking_the_user() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    QVERIFY(prepare(start_quietly()).first);
    QCOMPARE(qdbus_cast<QVariantMap>(fake->arguments[u"Unmount sdb1"_s].value(0)), no_question);
    for (const auto& call : {u"Format sdb1"_s, u"Format sdb"_s}) {
        QCOMPARE(qdbus_cast<QVariantMap>(fake->arguments[call].value(table_options_argument)), no_question);
    }
    const QVariantList partition = fake->arguments[u"CreatePartitionAndFormat sdb"_s];
    QCOMPARE(qdbus_cast<QVariantMap>(partition.value(partition_options_argument)), no_question);
    QCOMPARE(qdbus_cast<QVariantMap>(partition.value(file_system_options_argument)), no_question);
    QVERIFY(mount(drives->list().first().id).first);
    QCOMPARE(qdbus_cast<QVariantMap>(fake->arguments[u"Mount sdb1"_s].value(0)), no_question);
    QVERIFY(asked_for_no_password());
}

void DrivesTest::renaming_data() {
    QTest::addColumn<QString>("file_system");
    QTest::addColumn<QString>("label");
    QTest::newRow("FAT") << u"vfat"_s << u"MUSIC"_s;
    QTest::newRow("exFAT") << u"exfat"_s << u"My music"_s;
}

void DrivesTest::renaming() {
    QFETCH(const QString, file_system);
    QFETCH(const QString, label);
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, file_system, {}, {{u"IdLabel"_s, u"OLD"_s}});
    fake->set_mounted(u"sdb1"_s, {u"/media/me/OLD"_s});
    fake->add_stick(u"sdc"_s);
    fake->set_mounted(u"sdc1"_s, {u"/media/me/OTHER"_s});
    const Drive seen = start().first();
    QCOMPARE(seen.label, u"OLD"_s);
    QTRY_COMPARE(drives->list().first().free_space, told(free_bytes));
    QVERIFY(rename(seen, label).first);
    // The drive is closed for it, and only this one; no table or file system is made anew.
    QCOMPARE(fake->calls, (QStringList{u"Unmount sdb1"_s, u"SetLabel sdb1"_s}));
    QCOMPARE(fake->arguments[u"SetLabel sdb1"_s].value(0).toString(), label);
    QVERIFY(fake->may_ask[u"SetLabel sdb1"_s]);
    QVERIFY(!erased_something());
    const Drive renamed = drives->list().first();
    QCOMPARE(renamed.id, seen.id);
    QCOMPARE(renamed.label, label);
    QCOMPARE(renamed.state, DriveState::usable);
    QVERIFY(renamed.mount_point.isEmpty());
    QCOMPARE(fake->mounted(u"sdc1"_s), {u"/media/me/OTHER"_s});
    // It can be opened again right away.
    QVERIFY(mount(seen.id).first);
}

void DrivesTest::renaming_leaves_the_other_parts_open() {
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, u"vfat"_s);
    fake->add_partition(u"sdb2"_s, u"stick"_s, u"ext4"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/FILES"_s});
    fake->set_mounted(u"sdb2"_s, {u"/media/me/OTHER"_s});
    QVERIFY(rename(start_with_one(), u"MUSIC"_s).first);
    QCOMPARE(fake->calls, (QStringList{u"Unmount sdb1"_s, u"SetLabel sdb1"_s}));
    QCOMPARE(fake->mounted(u"sdb2"_s), {u"/media/me/OTHER"_s});
}

void DrivesTest::renaming_without_asking_the_user() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    QVERIFY(rename(start_quietly(), u"MUSIC"_s).first);
    QCOMPARE(qdbus_cast<QVariantMap>(fake->arguments[u"Unmount sdb1"_s].value(0)), no_question);
    QCOMPARE(qdbus_cast<QVariantMap>(fake->arguments[u"SetLabel sdb1"_s].value(1)), no_question);
    QVERIFY(asked_for_no_password());
}

void DrivesTest::renaming_to_no_name() {
    fake->add_stick(u"sdb"_s);
    fake->property(block_path(u"sdb1"_s), udisks::block, "IdLabel") = u"OLD"_s;
    QVERIFY(rename(start_with_one(), QString()).first);
    QCOMPARE(fake->arguments[u"SetLabel sdb1"_s].value(0).toString(), QString());
    QCOMPARE(drives->list().first().label, QString());
}

void DrivesTest::renaming_to_a_name_that_does_not_fit_data() {
    QTest::addColumn<QString>("file_system");
    QTest::addColumn<QString>("label");
    QTest::newRow("FAT small letters") << u"vfat"_s << u"Music"_s;
    QTest::newRow("FAT too long") << u"vfat"_s << u"ABCDEFGHIJKL"_s;
    QTest::newRow("FAT forbidden") << u"vfat"_s << u"A/B"_s;
    QTest::newRow("exFAT too long") << u"exfat"_s << u"ABCDEFGHIJKL"_s;
    QTest::newRow("exFAT forbidden") << u"exfat"_s << u"A*B"_s;
    QTest::newRow("exFAT spaces around") << u"exfat"_s << u" A"_s;
}

void DrivesTest::renaming_to_a_name_that_does_not_fit() {
    QFETCH(const QString, file_system);
    QFETCH(const QString, label);
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, file_system);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    QCOMPARE(rename(start_with_one(), label), std::pair(false, DriveError::bad_name));
    QCOMPARE(fake->calls, QStringList());
}

void DrivesTest::renaming_one_that_is_not_usable_data() {
    QTest::addColumn<QString>("file_system");
    QTest::addColumn<QString>("type");
    QTest::addColumn<quint64>("flags");
    QTest::newRow("image") << u"iso9660"_s << u"0x0c"_s << quint64{0};
    QTest::newRow("boot partition") << u"vfat"_s << u"0xef"_s << quint64{0};
    QTest::newRow("NTFS") << u"ntfs"_s << u"0x07"_s << quint64{0};
    QTest::newRow("ext4") << u"ext4"_s << u"0x83"_s << quint64{0};
    QTest::newRow("nothing") << QString() << u"0x0c"_s << quint64{0};
    // As a Raspberry Pi's card is told before it is opened: only warned of.
    QTest::newRow("marked to start a computer") << u"vfat"_s << u"0x0c"_s << active_in_mbr;
}

void DrivesTest::renaming_one_that_is_not_usable() {
    QFETCH(const QString, file_system);
    QFETCH(const QString, type);
    QFETCH(const quint64, flags);
    fake->add_drive(u"stick"_s);
    fake->add_disk(u"sdb"_s, u"stick"_s);
    fake->add_partition(u"sdb1"_s, u"stick"_s, file_system, {{u"Type"_s, type}, {u"Flags"_s, QVariant::fromValue(flags)}});
    const Drive seen = start_with_one();
    QVERIFY(seen.state != DriveState::usable);
    QCOMPARE(rename(seen, u"MUSIC"_s), std::pair(false, DriveError::locked));
    QCOMPARE(fake->calls, QStringList());
}

void DrivesTest::renaming_one_that_is_not_as_it_was_seen() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const Drive seen = start_with_one();
    fake->property(block_path(u"sdb1"_s), udisks::block, "IdLabel") = u"OTHER"_s;
    QCOMPARE(rename(seen, u"MUSIC"_s), std::pair(false, DriveError::changed));
    QCOMPARE(fake->calls, QStringList());
}

void DrivesTest::renaming_one_changed_while_it_is_unmounted() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->effects[u"Unmount sdb1"_s] = [this] { fake->add_partition(u"sdb2"_s, u"stick_sdb"_s, u"ext4"_s); };
    QCOMPARE(rename(start_with_one(), u"MUSIC"_s), std::pair(false, DriveError::changed));
    QVERIFY(!fake->calls.contains(u"SetLabel sdb1"_s));
}

// A card is opened and found free of boot files by the window; here its part turns out to be a boot partition only once
// it is unmounted.
void DrivesTest::renaming_one_made_to_start_a_computer_meanwhile() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const Drive seen = start_with_one();
    fake->effects[u"Unmount sdb1"_s] = [this] {
        fake->property(block_path(u"sdb1"_s), udisks::partition, "Type") = u"0xef"_s;
    };
    QCOMPARE(rename(seen, u"MUSIC"_s), std::pair(false, DriveError::changed));
    QVERIFY(!fake->calls.contains(u"SetLabel sdb1"_s));
}

void DrivesTest::a_drive_marked_to_start_a_computer_meanwhile_data() {
    QTest::addColumn<bool>("renaming");
    QTest::addColumn<bool>("read_only");
    QTest::newRow("prepare") << false << false;
    QTest::newRow("prepare, open read-only") << false << true;
    QTest::newRow("rename") << true << false;
    QTest::newRow("rename, open read-only") << true << true;
}

// Only the mark comes, which changes no more of the drive than mounting does. A drive open read-only is not renamed, so
// nothing of it is unmounted: its mark comes before the call.
void DrivesTest::a_drive_marked_to_start_a_computer_meanwhile() {
    QFETCH(const bool, renaming);
    QFETCH(const bool, read_only);
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    if (read_only) {
        write(u"mountinfo"_s, u"36 25 8:17 / /media/me/STICK ro - vfat /dev/sdb1 ro"_s);
    }
    const Drive seen = start_with_one();
    QCOMPARE(seen.reason, read_only ? DriveReason::mounted_read_only : DriveReason::none);
    const auto mark = [this] {
        fake->property(block_path(u"sdb1"_s), udisks::partition, "Flags") = QVariant::fromValue(active_in_mbr);
    };
    if (renaming && read_only) {
        mark();
    } else {
        fake->effects[u"Unmount sdb1"_s] = mark;
    }
    const auto answer = renaming ? rename(seen, u"MUSIC"_s) : prepare(seen);
    QCOMPARE(answer, std::pair(false, DriveError::changed));
    QVERIFY(!erased_something());
    QVERIFY(!fake->calls.contains(u"SetLabel sdb1"_s));
}

void DrivesTest::renaming_one_in_use() {
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    fake->errors[u"Unmount sdb1"_s] = u"org.freedesktop.UDisks2.Error.DeviceBusy"_s;
    const Drive seen = start_with_one();
    QCOMPARE(rename(seen, u"MUSIC"_s), std::pair(false, DriveError::busy));
    fake->errors = {{u"Unmount sdb1"_s, u"org.freedesktop.UDisks2.Error.Failed"_s}};
    QCOMPARE(rename(seen, u"MUSIC"_s), std::pair(false, DriveError::untouched));
    QVERIFY(!fake->calls.contains(u"SetLabel sdb1"_s));
    fake->errors.clear();
    QVERIFY(rename(seen, u"MUSIC"_s).first);
}

void DrivesTest::renaming_fails_data() {
    add_error_rows();
    QTest::newRow("failed") << u"org.freedesktop.UDisks2.Error.Failed"_s << DriveError::failed;
}

void DrivesTest::renaming_fails() {
    QFETCH(const QString, name);
    QFETCH(const DriveError, meaning);
    fake->add_stick(u"sdb"_s);
    fake->errors[u"SetLabel sdb1"_s] = name;
    const Drive seen = start_with_one();
    QCOMPARE(rename(seen, u"MUSIC"_s), std::pair(false, meaning));
    QCOMPARE(drives->list().first().label, QString());
    fake->errors.clear();
    QVERIFY(rename(seen, u"MUSIC"_s).first);
}

void DrivesTest::renaming_after_the_card_was_changed() {
    fake->add_stick(u"sdb"_s);
    const Drive seen = start_with_one();
    fake->property(drive_path(u"stick_sdb"_s), udisks::drive, "TimeMediaDetected") =
        QVariant::fromValue(plugged_in_at + card_later);
    QCOMPARE(rename(seen, u"MUSIC"_s), std::pair(false, DriveError::gone));
    QCOMPARE(fake->calls, QStringList());
}

void DrivesTest::renaming_while_the_list_stays_late_data() {
    add_moment_rows({{"before", {}}, {"after the unmount", {u"Unmount sdb1"_s}}});
}

// As preparing: another drive in the place of the one the user saw does not get the name.
void DrivesTest::renaming_while_the_list_stays_late() {
    QFETCH(const QStringList, calls);
    QFETCH(const int, late_lists);
    fake->add_stick(u"sdb"_s);
    if (!calls.isEmpty()) {
        fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    }
    const Drive seen = start_with_one();
    swap_unseen_on(calls.value(0), late_lists);
    QCOMPARE(rename(seen, u"MUSIC"_s), std::pair(false, DriveError::untouched));
    QCOMPARE(fake->calls, calls);
    // And again: the failure ends the job, and the drive that is there now can be renamed.
    fake->effects.clear();
    wait_for_the_other_drive();
    QCOMPARE(drives->list().first().label, u"PHOTOS"_s);
    QVERIFY(rename(drives->list().first(), u"MUSIC"_s).first);
}

void DrivesTest::work_that_is_done_while_the_list_stays_late_data() {
    add_moment_rows({{"ejected", {u"PowerOff stick_sdb"_s}},
                     {"prepared", {u"CanFormat Manager"_s, u"Format sdb1"_s, u"Format sdb"_s, u"CreatePartitionAndFormat sdb"_s}},
                     {"renamed", {u"SetLabel sdb1"_s}}});
}

// UDisks has answered the last call that changes the drive: a list that stays late after it does not make the work
// failed.
void DrivesTest::work_that_is_done_while_the_list_stays_late() {
    QFETCH(const QStringList, calls);
    QFETCH(const int, late_lists);
    fake->add_stick(u"sdb"_s);
    const Drive seen = start_with_one();
    fake->effects[calls.last()] = [this, late_lists] { fake->late_objects = late_lists; };
    const auto answer = calls.contains(u"PowerOff stick_sdb"_s) ? eject(seen.id)
                        : calls.contains(u"SetLabel sdb1"_s)    ? rename(seen, u"MUSIC"_s)
                                                                : prepare(seen);
    QVERIFY(answer.first);
    QCOMPARE(fake->calls, calls);
}

void DrivesTest::udisks_dies_while_renaming() {
    fake->add_stick(u"sdb"_s);
    fake->effects[u"SetLabel sdb1"_s] = [this] { fake->die(); };
    fake->silent.insert(u"SetLabel sdb1"_s);
    QCOMPARE(rename(start_with_one(), u"MUSIC"_s), std::pair(false, DriveError::no_service));
}

void DrivesTest::names_for_a_prepared_drive_data() {
    QTest::addColumn<QString>("text");
    QTest::addColumn<QString>("name");
    QTest::newRow("as it is") << u"MUSIC 2"_s << u"MUSIC 2"_s;
    QTest::newRow("small letters") << u"My music"_s << u"MY MUSIC"_s;
    QTest::newRow("accents") << u"Piesne ťažké"_s << u"PIESNE TAZK"_s;
    QTest::newRow("forbidden") << u"A/B:*?\"<>|+=,;.[]C"_s << u"ABC"_s;
    QTest::newRow("too long") << u"0123456789 ABC"_s << u"0123456789"_s;
    QTest::newRow("spaces around") << u"  A B "_s << u"A B"_s;
    QTest::newRow("nothing left") << u"日本"_s << QString();
    QTest::newRow("empty") << QString() << QString();
}

void DrivesTest::names_for_a_prepared_drive() {
    QFETCH(const QString, text);
    QFETCH(const QString, name);
    QCOMPARE(prepared_label(text), name);
    QCOMPARE(prepared_label(name), name);
}

void DrivesTest::the_one_partition() {
    constexpr qint64 first_fat32 = 512LL * 1024 * 1024;
    QCOMPARE(prepared_partition(partition_offset + first_fat32, FileSystemKind::fat),
             (PreparedPartition{.start = partition_offset, .size = 0, .type = u"0x0c"_s}));
    QCOMPARE(prepared_partition(partition_offset + first_fat32 - 1, FileSystemKind::fat).type, u"0x0e"_s);
    QCOMPARE(prepared_partition(partition_offset + first_fat32 - 1, FileSystemKind::exfat).type, u"0x07"_s);
}

void DrivesTest::deleted_in_a_slot() {
    fake->add_stick(u"sdb"_s);
    drives = std::make_unique<Drives>(sources());
    bool deleted = false;
    connect(drives.get(), &Drives::changed, this, [&] {
        drives.release()->deleteLater();
        deleted = true;
    });
    QTRY_VERIFY(deleted);
    QTest::qWait(no_more_signals_ms);
    QCOMPARE(fake->calls, QStringList());
}

void DrivesTest::the_list_replaced_in_a_slot_data() {
    QTest::addColumn<bool>("deleted");
    QTest::newRow("pulled out while the slot runs an event loop") << false;
    QTest::newRow("deleted") << true;
}

// The mount is told right after a changed() whose slot may do either.
void DrivesTest::the_list_replaced_in_a_slot() {
    QFETCH(const bool, deleted);
    fake->add_stick(u"sdb"_s);
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const auto answers = std::make_shared<QSemaphore>();
    DriveSources slow = sources();
    slow.open_to_user = [answers](const QString&) {
        answers->acquire();
        return true;
    };
    slow.patience = short_patience;
    drives = std::make_unique<Drives>(slow);
    QTRY_COMPARE(drives->list().size(), 1);
    QTRY_VERIFY(drives->list().first().free_space);
    const QString id = drives->list().first().id;
    bool replaced = false;
    connect(drives.get(), &Drives::changed, this, [&] {
        if (std::exchange(replaced, true)) {
            return;
        }
        if (deleted) {
            drives.reset();
            return;
        }
        fake->objects.clear();
        fake->tell();
        QTRY_VERIFY(drives->list().isEmpty());
    });
    QStringList places;
    connect(drives.get(), &Drives::mounted, this, [&](const QString&, const QString& place) { places.append(place); });
    drives->mount(id);
    QTRY_VERIFY(replaced);
    QTest::qWait(no_more_signals_ms);
    QCOMPARE(places, deleted ? QStringList() : QStringList{u"/media/me/STICK"_s});
    answers->release(many_answers);
}

void DrivesTest::a_swap_under_the_same_id_changes_nothing_data() {
    QTest::addColumn<bool>("twins");
    QTest::addColumn<bool>("renames");
    QTest::addColumn<bool>("counted");
    QTest::addColumn<bool>("other_volume");
    QTest::addColumn<QString>("on_call");
    QTest::addColumn<DriveError>("error");
    struct Kind {
        const char* name;
        bool counted;
        bool other_volume;
    };
    // A copied card has the same volume id; a kernel before 5.15 has no number.
    constexpr std::array kinds{Kind{"both numbers new", true, true}, Kind{"a copy", true, false},
                               Kind{"not counted", false, true}};
    for (const Kind& kind : kinds) {
        for (const bool twins : {false, true}) {
            for (const bool renames : {false, true}) {
                const QString what = u"%1, %2, %3"_s.arg(QLatin1StringView(kind.name), twins ? u"one of twins"_s : u"card"_s,
                                                         renames ? u"rename"_s : u"prepare"_s);
                QTest::newRow(qPrintable(what + u", at the question"_s))
                    << twins << renames << kind.counted << kind.other_volume << QString() << DriveError::changed;
                QTest::newRow(qPrintable(what + u", during the unmount"_s))
                    << twins << renames << kind.counted << kind.other_volume << u"Unmount sdb1"_s << DriveError::changed;
            }
        }
        if (kind.counted) {
            // The old contents went, so no word of nothing being erased; the new one is left alone.
            QTest::newRow(qPrintable(QLatin1StringView(kind.name) + u", card, prepare, after the old table went"_s))
                << false << false << true << kind.other_volume << u"Format sdb"_s << DriveError::gone;
            QTest::newRow(qPrintable(QLatin1StringView(kind.name) + u", card, prepare, after the old file system went"_s))
                << false << false << true << kind.other_volume << u"Format sdb1"_s << DriveError::gone;
        }
    }
}

// The id stays, as UDisks tells nothing of the swap: the kernel's number and the volume id do.
void DrivesTest::a_swap_under_the_same_id_changes_nothing() {
    QFETCH(const bool, twins);
    QFETCH(const bool, renames);
    QFETCH(const bool, counted);
    QFETCH(const bool, other_volume);
    QFETCH(const QString, on_call);
    QFETCH(const DriveError, error);
    if (twins) {
        add_twins();
        fake->property(block_path(u"sdb1"_s), udisks::block, "IdUUID") = u"1234-ABCD"_s;
        make_sysfs(u"sdb"_s, u"devices/usb1/block/sdb"_s);
        set_disk_sequence(disk_sequence);
    } else {
        add_numbered_stick();
        fake->set_mounted(u"sdb1"_s, {u"/media/me/sdb"_s});
    }
    const Drive seen = start().first();
    QCOMPARE(seen.device, u"/dev/sdb1"_s);
    if (on_call.isEmpty()) {
        swap_under_the_same_id(counted, other_volume);
    } else {
        fake->effects[on_call] = [this, counted, other_volume] { swap_under_the_same_id(counted, other_volume); };
    }
    QCOMPARE(renames ? rename(seen, u"NEW"_s) : prepare(seen), std::pair(false, error));
    QCOMPARE(drives->list().first().id, seen.id);
    if (!on_call.startsWith(u"Format"_s)) {
        QVERIFY(!erased_something());
    }
    if (on_call != u"Format sdb"_s) {
        QVERIFY(!fake->calls.contains(u"Format sdb"_s));
    }
    QVERIFY(!fake->calls.contains(u"CreatePartitionAndFormat sdb"_s));
    QVERIFY(!fake->calls.contains(u"SetLabel sdb1"_s));
    // What is there now can be worked on once it was seen.
    fake->effects.clear();
    const Drive now = drives->list().first();
    QVERIFY((renames ? rename(now, u"NEW"_s) : prepare(now)).first);
}

void DrivesTest::a_medium_counted_anew_keeps_its_id_and_is_opened_anew_data() {
    QTest::addColumn<bool>("read_only");
    QTest::newRow("open") << false;
    // As the kernel leaves a mount whose medium went.
    QTest::newRow("open read-only by now") << true;
}

// The number may rise for a medium that stayed in: no reason to take it for another, but its mount may be the old one's.
void DrivesTest::a_medium_counted_anew_keeps_its_id_and_is_opened_anew() {
    QFETCH(const bool, read_only);
    add_numbered_stick();
    const Drive before = start_with_one();
    QVERIFY(mount(before.id).first);
    QTRY_COMPARE(drives->list().first().free_space, told(free_bytes));
    if (read_only) {
        write(u"mountinfo"_s, u"36 25 8:17 / /media/me/sdb1 ro - vfat /dev/sdb1 ro"_s);
    }
    const QSignalSpy changed(drives.get(), &Drives::changed);
    set_disk_sequence(disk_sequence + 1);
    drives->refresh();
    QTRY_COMPARE(changed.size(), 1);
    const Drive counted = drives->list().first();
    QCOMPARE(counted.id, before.id);
    QCOMPARE(counted.disk_sequence, std::optional(quint64{disk_sequence + 1}));
    QCOMPARE(counted.mount_point, QString());
    QVERIFY(counted.old_mount);
    QCOMPARE(counted.state, DriveState::usable);
    QVERIFY(!counted.free_space);
    QCOMPARE(drives->details(before.id)->mount_options, QString());
    // The old mount is closed first, with no question for a password.
    fake->calls.clear();
    write(u"mountinfo"_s, QString());
    QVERIFY(mount(before.id).first);
    QCOMPARE(fake->calls, (QStringList{u"Unmount sdb1"_s, u"Mount sdb1"_s}));
    QVERIFY(!fake->may_ask[u"Unmount sdb1"_s]);
    QVERIFY(fake->may_ask[u"Mount sdb1"_s]);
    QCOMPARE(drives->list().first().mount_point, u"/media/me/sdb1"_s);
    // Once is enough.
    QVERIFY(mount(before.id).first);
    QCOMPARE(fake->calls.size(), 2);
    QVERIFY(prepare(drives->list().first()).first);
}

void DrivesTest::an_old_mount_that_stays_is_not_the_new_medium_s_data() {
    QTest::addColumn<QString>("name");
    QTest::addColumn<bool>("goes_on");
    QTest::addColumn<int>("tries");
    QTest::addColumn<DriveError>("error");
    // Who still reads from it may be done in a moment.
    QTest::newRow("in use") << u"org.freedesktop.UDisks2.Error.DeviceBusy"_s << false << 1 + settling_tries << DriveError::busy;
    QTest::newRow("another user's") << u"org.freedesktop.UDisks2.Error.NotAuthorized"_s << false << 1 << DriveError::not_allowed;
    QTest::newRow("closed by another program") << u"org.freedesktop.UDisks2.Error.NotMounted"_s << true << 1 << DriveError::failed;
}

void DrivesTest::an_old_mount_that_stays_is_not_the_new_medium_s() {
    QFETCH(const QString, name);
    QFETCH(const bool, goes_on);
    QFETCH(const int, tries);
    QFETCH(const DriveError, error);
    add_numbered_stick();
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const Drive before = start_with_one();
    set_disk_sequence(disk_sequence + 1);
    fake->errors[u"Unmount sdb1"_s] = name;
    if (goes_on) {
        fake->effects[u"Unmount sdb1"_s] = [this] { fake->set_mounted(u"sdb1"_s, {}); };
    }
    const auto answer = mount(before.id);
    QCOMPARE(answer.first, goes_on);
    if (goes_on) {
        QCOMPARE(fake->calls, (QStringList{u"Unmount sdb1"_s, u"Mount sdb1"_s}));
        return;
    }
    QCOMPARE(answer.second, error);
    QCOMPARE(fake->calls, QStringList(tries, u"Unmount sdb1"_s));
    QCOMPARE(drives->list().first().mount_point, QString());
    // Free by now.
    fake->errors.clear();
    QVERIFY(mount(before.id).first);
}

void DrivesTest::every_old_mount_is_closed() {
    add_numbered_stick();
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s, u"/mnt/stick"_s});
    const Drive before = start_with_one();
    set_disk_sequence(disk_sequence + 1);
    QVERIFY(mount(before.id).first);
    QCOMPARE(fake->calls, (QStringList{u"Unmount sdb1"_s, u"Unmount sdb1"_s, u"Mount sdb1"_s}));
    QCOMPARE(drives->list().first().mount_point, u"/media/me/sdb1"_s);
}

// Mounted by the desktop as soon as the old mount is closed, before the list is read again.
void DrivesTest::a_new_mount_in_the_place_of_the_old_one_stays() {
    add_numbered_stick();
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const Drive before = start_with_one();
    set_disk_sequence(disk_sequence + 1);
    fake->effects[u"Unmount sdb1"_s] = [this] {
        QTimer::singleShot(0, fake.get(), [this] { fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s}); });
    };
    QVERIFY(mount(before.id).first);
    QCOMPARE(fake->calls, QStringList{u"Unmount sdb1"_s});
    QCOMPARE(drives->list().first().mount_point, u"/media/me/STICK"_s);
}

void DrivesTest::a_medium_counted_anew_while_it_is_opened_data() {
    QTest::addColumn<std::optional<bool>>("answer");
    QTest::newRow("the old mount may be written to") << std::optional(true);
    QTest::newRow("it answers no more") << std::optional(false);
    QTest::newRow("no answer in time") << std::optional<bool>();
}

// Mounted by the desktop and asked whether this user may write there when the number rises: the medium is opened, not
// told as one that cannot be.
void DrivesTest::a_medium_counted_anew_while_it_is_opened() {
    QFETCH(const std::optional<bool>, answer);
    add_numbered_stick();
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const auto answers = std::make_shared<QSemaphore>();
    const auto asked = std::make_shared<std::atomic<int>>(0);
    DriveSources counted = sources();
    counted.open_to_user = [this, answers, asked, answer](const QString& place) -> std::optional<bool> {
        if (place != u"/media/me/STICK"_s) {
            return true;
        }
        set_disk_sequence(disk_sequence + 1);
        ++*asked;
        if (!answer) {
            answers->acquire();
        }
        return answer;
    };
    if (!answer) {
        counted.patience = short_patience;
    }
    drives = std::make_unique<Drives>(counted);
    QTRY_COMPARE(drives->list().size(), 1);
    const QString id = drives->list().first().id;
    const auto [mounted, error] = mount(id);
    answers->release(many_answers);
    QVERIFY(mounted);
    QCOMPARE(asked->load(), 1);
    QCOMPARE(fake->calls, (QStringList{u"Unmount sdb1"_s, u"Mount sdb1"_s}));
    QCOMPARE(drives->list().first().id, id);
    QCOMPARE(drives->list().first().mount_point, u"/media/me/sdb1"_s);
}

void DrivesTest::a_drive_is_tried_again_after_its_old_mount_data() {
    QTest::addColumn<bool>("part_gone");
    QTest::addColumn<bool>("closed_elsewhere");
    QTest::newRow("its partition is gone for a moment") << true << false;
    QTest::newRow("its partition is gone before the old mount could be closed") << true << true;
    QTest::newRow("the first mount fails") << false << false;
}

// With nothing mounted any more the kernel reads the partition table again.
void DrivesTest::a_drive_is_tried_again_after_its_old_mount() {
    QFETCH(const bool, part_gone);
    QFETCH(const bool, closed_elsewhere);
    add_numbered_stick();
    fake->set_mounted(u"sdb1"_s, {u"/media/me/STICK"_s});
    const Drive before = start_with_one();
    set_disk_sequence(disk_sequence + 1);
    int mounts = 0;
    if (closed_elsewhere) {
        fake->errors[u"Unmount sdb1"_s] = u"org.freedesktop.DBus.Error.UnknownObject"_s;
    }
    if (part_gone) {
        fake->effects[u"Unmount sdb1"_s] = [this] {
            const QDBusObjectPath path(block_path(u"sdb1"_s));
            fake->set_mounted(u"sdb1"_s, {});
            const Interfaces part = fake->objects.value(path);
            QTimer::singleShot(short_settling / 2, fake.get(), [this, path, part] { fake->objects[path] = part; });
            // Once the call, which looks at the object, is answered.
            QTimer::singleShot(0, fake.get(), [this, path] { fake->objects.remove(path); });
        };
    } else {
        fake->errors[u"Mount sdb1"_s] = u"org.freedesktop.UDisks2.Error.Failed"_s;
        fake->effects[u"Mount sdb1"_s] = [this, &mounts] {
            if (++mounts > 1) {
                fake->errors.clear();
            }
        };
    }
    QVERIFY(mount(before.id).first);
    QCOMPARE(drives->list().first().volume_id, before.volume_id);
    QCOMPARE(fake->calls.count(u"Unmount sdb1"_s), 1);
}

void DrivesTest::udisks_is_asked_again_when_it_stays_away() {
    make_udisks_startable();
    add_numbered_stick();
    DriveSources impatient = sources();
    impatient.absence = short_absence;
    drives = std::make_unique<Drives>(impatient);
    QTRY_COMPARE(drives->list().size(), 1);
    const Drive before = drives->list().first();
    // It dies and nothing else asks for it.
    server().unregisterService(service);
    QTRY_COMPARE(drives->service(), DriveService::missing);
    QCOMPARE(starts(), 0);
    QTRY_COMPARE(starts(), 1);
    start_service();
    QTRY_COMPARE(drives->service(), DriveService::ready);
    QCOMPARE(drives->list().first().id, before.id);
    // One that stays away is not asked for ever.
    QTest::qWait(longest_absence * 2);
    const qsizetype asked = starts();
    server().unregisterService(service);
    QTRY_COMPARE_WITH_TIMEOUT(starts(), asked + absence_tries, longest_absence * 10);
    QTest::qWait(longest_absence * 2);
    QCOMPARE(starts(), asked + absence_tries);
    QCOMPARE(drives->service(), DriveService::missing);
    // And back all the same, however late.
    start_service();
    QTRY_COMPARE(drives->service(), DriveService::ready);
}

void DrivesTest::udisks_that_dies_again_and_again_is_not_asked_for_ever() {
    make_udisks_startable();
    DriveSources impatient = sources();
    impatient.absence = short_absence;
    drives = std::make_unique<Drives>(impatient);
    QTRY_COMPARE(drives->service(), DriveService::ready);
    for (int death = 0; death < 2; ++death) {
        const qsizetype asked = starts();
        server().unregisterService(service);
        QTRY_VERIFY(starts() > asked);
        start_service();
        QTRY_COMPARE(drives->service(), DriveService::ready);
    }
    server().unregisterService(service);
    QTest::qWait(longest_absence * 2);
    // All tries together, one of which may have met the UDisks that was there again.
    const qsizetype asked = starts();
    QCOMPARE_LE(asked, absence_tries);
    QTest::qWait(longest_absence);
    QCOMPARE(starts(), asked);
}

} // namespace

QTEST_GUILESS_MAIN(DrivesTest)

#include "drives_test.moc"
