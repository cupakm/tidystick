// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What UDisks says about the computer's block devices, turned into the drives to list.
#pragma once

#include "drive.h"

#include <QDBusArgument>
#include <QDBusObjectPath>
#include <QList>
#include <QMap>
#include <QString>
#include <QVariantMap>

#include <QtTypes>

#include <optional>

namespace tidystick {

using Interfaces = QMap<QString, QVariantMap>;
// The answer of org.freedesktop.DBus.ObjectManager.GetManagedObjects.
using Objects = QMap<QDBusObjectPath, Interfaces>;

namespace udisks {
inline constexpr auto service = "org.freedesktop.UDisks2";
inline constexpr auto root = "/org/freedesktop/UDisks2";
inline constexpr auto manager_object = "/org/freedesktop/UDisks2/Manager";
inline constexpr auto block = "org.freedesktop.UDisks2.Block";
inline constexpr auto drive = "org.freedesktop.UDisks2.Drive";
inline constexpr auto encrypted = "org.freedesktop.UDisks2.Encrypted";
inline constexpr auto file_system = "org.freedesktop.UDisks2.Filesystem";
inline constexpr auto manager = "org.freedesktop.UDisks2.Manager";
inline constexpr auto loop = "org.freedesktop.UDisks2.Loop";
inline constexpr auto partition = "org.freedesktop.UDisks2.Partition";
inline constexpr auto partition_table = "org.freedesktop.UDisks2.PartitionTable";
inline constexpr auto swap = "org.freedesktop.UDisks2.Swapspace";
} // namespace udisks

// An fstab or crypttab line as the Block interface's property Configuration holds it.
struct ConfigurationLine {
    QString file;
    QVariantMap details;
};

const QDBusArgument& operator>>(const QDBusArgument& argument, ConfigurationLine& line);
QDBusArgument& operator<<(QDBusArgument& argument, const ConfigurationLine& line);

enum class SwitchOff { none, eject_medium, power_off };

struct FoundDrive {
    Drive drive;
    DriveDetails details;
    // UDisks' objects: the drive's (none for a loop device), the whole device's, and the file system's the files are on
    // (may be none).
    QString drive_path;
    QString whole_path;
    QString files_path;
    // The partition with a file system that starts where prepare() puts the new one (may be none).
    QString start_path;
    // The block objects of the drive mounted now, those inside an opened encrypted part among them, and the encrypted
    // parts open now.
    QList<QString> mounted_paths;
    QList<QString> opened_paths;
    // The whole device's first.
    QList<quint64> device_numbers;
    // Every place the files are mounted at, the drive's mount_point first.
    QStringList mount_points;
    SwitchOff switch_off = SwitchOff::none;
};

// In the order plugged in, without their free space. Reads sysfs and the mount table.
QList<FoundDrive> find_drives(const Objects& objects, const DriveSources& sources);

// Whether both are the same drive with the same medium in it, never taken out between the two readings, whatever UDisks
// did meanwhile. No when it is not sure.
bool same_medium(const FoundDrive& before, const FoundDrive& now);

// Whether something else is built on one of the devices (LVM, RAID, what an opened encrypted part holds), as sysfs
// tells; the drive's own devices do not count.
bool in_use_by_another_device(const FoundDrive& found, const QString& sys);

} // namespace tidystick

Q_DECLARE_METATYPE(tidystick::ConfigurationLine)
