// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "find_drives.h"

#include <QByteArray>
#include <QByteArrayList>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSet>
#include <QStringList>

#include <algorithm>
#include <array>
#include <functional>
#include <iterator>
#include <utility>

#include <sys/sysmacros.h>

namespace tidystick {

using namespace Qt::StringLiterals;

const QDBusArgument& operator>>(const QDBusArgument& argument, ConfigurationLine& line) {
    argument.beginStructure();
    argument >> line.file >> line.details;
    argument.endStructure();
    return argument; // NOLINT(bugprone-return-const-ref-from-parameter): the form Qt D-Bus gives this operator
}

QDBusArgument& operator<<(QDBusArgument& argument, const ConfigurationLine& line) {
    argument.beginStructure();
    argument << line.file << line.details;
    argument.endStructure();
    return argument;
}

namespace {

// The types of partitions that are for starting a computer: in a GPT the EFI system partition, the extended boot loader
// partition, GRUB's BIOS boot partition; in an MBR table the first two (UEFI specification, "GPT Partition Entry" and
// "Legacy MBR"; Boot Loader Specification, "The Partitions"; GRUB manual, "BIOS installation").
constexpr std::array boot_types{"c12a7328-f81f-11d2-ba4b-00a0c93ec93b"_L1, "bc13c2ff-59e6-4262-a352-b275fd6f7172"_L1,
                                "21686148-6449-6e6f-744e-656564454649"_L1, "0xef"_L1, "0xea"_L1};
// The bits that mark a partition as the one to start from: bit 7 of an MBR entry's first byte, bit 2 of a GPT entry's
// attributes.
constexpr quint64 active_in_mbr = 0x80;
constexpr quint64 active_in_gpt = 0x4;

// A stick's medium is there when the stick is; one that came this much later was put into a reader.
constexpr quint64 late_medium_microseconds = 10'000'000;
// Parts of the model names card readers give themselves, in lower case.
constexpr std::array reader_names{"reader"_L1, "card"_L1, "crw"_L1, "sd/mmc"_L1, "storage device"_L1};
// What the hardware database (usb.ids) calls a card reader by its USB id: "SD Card Reader and Writer", "SDXC and
// microSDXC CardReader", "USB 2.0 Card Reader"; the word alone covers "card reader" and "cardreader" in any case.
constexpr auto reader_database_word = "reader"_L1;
// The line of a udev record that holds that name, and where the records of the system are kept: one file per device
// node, named by its type, major and minor number.
constexpr auto database_model_line = "E:ID_MODEL_FROM_DATABASE="_L1;
constexpr auto udev_record_format = "%1/c%2:%3"_L1;

// Deeper than any stack of encrypted devices.
constexpr int deepest_stack = 16;

// The places a stick or card is mounted at: one mounted anywhere else belongs to the system.
constexpr std::array removable_places{"/media/"_L1, "/run/media/"_L1, "/mnt/"_L1};
constexpr auto home_place = "/home/"_L1;

QString text(const QByteArray& zero_ended) {
    return QFile::decodeName(zero_ended.constData());
}

QString line_of(const QString& file_name) {
    QFile file(file_name);
    return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()).trimmed() : QString();
}

bool system_place(const QString& mount_point) {
    const QString place = mount_point + u'/';
    if (std::ranges::any_of(removable_places, [&](QLatin1StringView start) { return place.startsWith(start); })) {
        return false;
    }
    // A folder inside somebody's home is no part of the system, the home itself is.
    return !(place.startsWith(home_place) && mount_point.mid(home_place.size()).contains(u'/'));
}

bool is_fat(const QString& file_system) {
    return nameable_file_system(file_system).has_value();
}

// A block device as UDisks describes it.
struct Block {
    QString path;
    Interfaces interfaces;

    bool has(const char* interface) const {
        return interfaces.contains(QLatin1StringView(interface));
    }

    template <typename Value>
    Value get(const char* interface, const char* name) const {
        return qdbus_cast<Value>(interfaces.value(QLatin1StringView(interface)).value(QLatin1StringView(name)));
    }

    template <typename Value>
    Value get(const char* name) const {
        return get<Value>(udisks::block, name);
    }

    QString object(const char* interface, const char* name) const {
        return get<QDBusObjectPath>(interface, name).path();
    }

    QString object(const char* name) const {
        return object(udisks::block, name);
    }

    QString device() const {
        return text(get<QByteArray>("Device"));
    }

    QString file_system() const {
        return get<QString>("IdType");
    }

    quint64 number() const {
        return get<quint64>("DeviceNumber");
    }

    QStringList mount_points() const {
        QStringList places;
        const auto stored = get<QByteArrayList>(udisks::file_system, "MountPoints");
        std::ranges::transform(stored, std::back_inserter(places), text);
        return places;
    }

    // Mounted as a part of the system now, in use as swap, or meant for either in fstab.
    bool system() const {
        if (std::ranges::any_of(mount_points(), system_place) || get<bool>(udisks::swap, "Active")) {
            return true;
        }
        return std::ranges::any_of(get<QList<ConfigurationLine>>("Configuration"), [](const ConfigurationLine& line) {
            if (line.file != "fstab"_L1) {
                return false;
            }
            const QString place = text(line.details.value(u"dir"_s).toByteArray());
            const QString type = text(line.details.value(u"type"_s).toByteArray());
            return type == "swap"_L1 || (place.startsWith(u'/') && system_place(QDir::cleanPath(place)));
        });
    }
};

QString sysfs_folder(const QString& sys, quint64 device_number) {
    return sys + u"/dev/block/%1:%2"_s.arg(gnu_dev_major(device_number)).arg(gnu_dev_minor(device_number));
}

std::optional<quint64> number_in(const QString& dev_file) {
    const QStringList parts = line_of(dev_file).split(u':');
    if (parts.size() != 2) {
        return std::nullopt;
    }
    return gnu_dev_makedev(parts[0].toUInt(), parts[1].toUInt());
}

std::optional<quint64> disk_sequence(const QString& sys, quint64 device_number) {
    bool known = false;
    const quint64 number = line_of(sysfs_folder(sys, device_number) + "/diskseq"_L1).toULongLong(&known);
    return known ? std::optional(number) : std::nullopt;
}

// What a device lies on: a partition's disk, what an encrypted, LVM or RAID device is made of.
QList<quint64> directly_below(const QString& sys, quint64 device_number) {
    const QString folder = QFileInfo(sysfs_folder(sys, device_number)).canonicalFilePath();
    if (folder.isEmpty()) {
        return {};
    }
    const QDir slaves(folder + "/slaves"_L1);
    QStringList below;
    const auto names = slaves.entryList(QDir::AllEntries | QDir::NoDotAndDotDot);
    std::ranges::transform(names, std::back_inserter(below), [&](const QString& name) { return slaves.filePath(name); });
    if (QFile::exists(folder + "/partition"_L1)) {
        below += QFileInfo(folder).path();
    }
    QList<quint64> numbers;
    for (const QString& device : std::as_const(below)) {
        if (const auto number = number_in(device + "/dev"_L1)) {
            numbers.append(*number);
        }
    }
    return numbers;
}

void add_with_those_below(const QString& sys, quint64 device_number, QSet<quint64>& numbers) {
    QList<quint64> left{device_number};
    while (!left.isEmpty()) {
        const quint64 number = left.takeLast();
        if (!numbers.contains(number)) {
            numbers.insert(number);
            left += directly_below(sys, number);
        }
    }
}

// The sysfs folder of the USB device the block device hangs on; empty when it is not on USB.
QString usb_device_folder(const QString& sys, quint64 device_number) {
    const QString top = QFileInfo(sys).canonicalFilePath();
    QString folder = QFileInfo(sysfs_folder(sys, device_number)).canonicalFilePath();
    while (!folder.isEmpty() && folder.startsWith(top) && folder != top) {
        if (QFile::exists(folder + "/busnum"_L1)) {
            return folder;
        }
        folder = QFileInfo(folder).path();
    }
    return {};
}

// What the hardware database calls the USB device the block device hangs on, from udev's record of the device node that
// `dev` in its sysfs folder names (readable by everybody); empty when there is none.
QString usb_database_model(const DriveSources& sources, quint64 device_number) {
    const QString usb = usb_device_folder(sources.sys, device_number);
    if (usb.isEmpty()) {
        return {};
    }
    const auto node = number_in(usb + "/dev"_L1);
    if (!node) {
        return {};
    }
    // The multi-argument arg() fills every place at once, so a folder name with a % in it is left as it is.
    QFile record(QString(udev_record_format)
                     .arg(sources.udev_data, QString::number(gnu_dev_major(*node)), QString::number(gnu_dev_minor(*node))));
    if (!record.open(QIODevice::ReadOnly)) {
        return {};
    }
    while (!record.atEnd()) {
        const QString line = QString::fromUtf8(record.readLine());
        if (line.startsWith(database_model_line)) {
            return line.mid(database_model_line.size()).trimmed();
        }
    }
    return {};
}

// Whether the device hangs on a USB port nobody can unplug it from, such as a laptop's own card reader.
bool on_a_fixed_port(const QString& sys, quint64 device_number) {
    const QString usb = usb_device_folder(sys, device_number);
    return !usb.isEmpty() && line_of(usb + "/removable"_L1) == "fixed"_L1;
}

// How mountinfo writes a space, tab, line break or backslash in a path: \ and three octal digits.
QString unescaped(const QByteArray& field) {
    constexpr qsizetype digits = 3;
    constexpr int octal = 8;
    QByteArray path;
    for (qsizetype place = 0; place < field.size(); ++place) {
        bool good = false;
        const int code = field[place] == '\\' ? field.mid(place + 1, digits).toInt(&good, octal) : 0;
        path += good ? static_cast<char>(code) : field[place];
        place += good ? digits : 0;
    }
    return QFile::decodeName(path);
}

// What the system says of one mount (proc(5), /proc/pid/mountinfo).
struct MountOptions {
    QByteArrayList of_mount;
    QByteArrayList of_file_system;

    bool read_only() const { return of_mount.contains("ro") || of_file_system.contains("ro"); }

    // The mount's options, then those of the file system it has not repeated.
    QString text() const {
        QByteArrayList all = of_mount;
        for (const QByteArray& option : of_file_system) {
            if (!all.contains(option)) {
                all.append(option);
            }
        }
        return QString::fromUtf8(all.join(','));
    }
};

// The options of every mount point; a mount over an earlier one replaces it.
QHash<QString, MountOptions> mount_table(const QString& mounts) {
    constexpr qsizetype place_field = 4;
    constexpr qsizetype options_field = 5;
    constexpr qsizetype file_system_options_field = 2;
    constexpr QByteArrayView between = " - ";
    QHash<QString, MountOptions> table;
    QFile file(mounts);
    if (!file.open(QIODevice::ReadOnly)) {
        return table;
    }
    const QByteArrayList lines = file.readAll().split('\n');
    for (const QByteArray& line : lines) {
        const qsizetype separator = line.indexOf(between);
        if (separator < 0) {
            continue;
        }
        const QByteArrayList mount = line.first(separator).split(' ');
        const QByteArrayList file_system = line.sliced(separator + between.size()).split(' ');
        table.insert(unescaped(mount.value(place_field)), {.of_mount = mount.value(options_field).split(','),
                                                           .of_file_system = file_system.value(file_system_options_field).split(',')});
    }
    return table;
}

struct Verdict {
    DriveState state = DriveState::usable;
    DriveReason reason = DriveReason::none;
};

Verdict locked(DriveReason reason) {
    return {DriveState::locked, reason};
}

class Finder {
public:
    Finder(const Objects& objects, const DriveSources& sources)
        : sources(sources), mounted(mount_table(sources.mounts)) {
        for (const auto& [path, interfaces] : objects.asKeyValueRange()) {
            if (interfaces.contains(QLatin1StringView(udisks::block))) {
                blocks.append({path.path(), interfaces});
            } else if (interfaces.contains(QLatin1StringView(udisks::drive))) {
                drives.append({path.path(), interfaces});
            }
        }
        std::ranges::sort(blocks, {}, [](const Block& block) { return block.device(); });
        for (const Block& block : std::as_const(blocks)) {
            if (block.system()) {
                add_system(block);
            }
        }
    }

    QList<FoundDrive> find() const {
        QList<std::pair<quint64, FoundDrive>> in_time;
        for (const Block& drive : drives) {
            const QList<const Block*> wholes = wholes_of(drive);
            for (const Block* whole : wholes) {
                if (listed(drive, *whole)) {
                    in_time.append({drive.get<quint64>(udisks::drive, "TimeMediaDetected"),
                                    found(drive, *whole, wholes.size() > 1)});
                }
            }
        }
        for (const Block& block : blocks) {
            if (block.has(udisks::loop) && sources.loop_devices.contains(block.device()) && !is_system(block)) {
                in_time.append({0, found_loop(block)});
            }
        }
        std::ranges::stable_sort(in_time, {}, &std::pair<quint64, FoundDrive>::first);
        QList<FoundDrive> result;
        std::ranges::transform(in_time, std::back_inserter(result), &std::pair<quint64, FoundDrive>::second);
        return result;
    }

private:
    const DriveSources& sources;
    QHash<QString, MountOptions> mounted;
    QList<Block> blocks;
    QList<Block> drives;
    QSet<quint64> system_numbers;
    QSet<QString> system_drives;

    const Block* block_at(const QString& path) const {
        const auto found = std::ranges::find(blocks, path, &Block::path);
        return found == blocks.end() ? nullptr : &*found;
    }

    void add_system(const Block& block) {
        add_with_those_below(sources.sys, block.number(), system_numbers);
        const Block* below = &block;
        for (int depth = 0; below != nullptr && depth < deepest_stack; ++depth) {
            system_numbers.insert(below->number());
            system_drives.insert(below->object("Drive"));
            below = block_at(below->object("CryptoBackingDevice"));
        }
    }

    bool is_system(const Block& block) const {
        return system_numbers.contains(block.number());
    }

    // One, but for sticks UDisks takes for one drive, as it tells them apart by their serial number.
    QList<const Block*> wholes_of(const Block& drive) const {
        QList<const Block*> wholes;
        for (const Block& block : blocks) {
            if (block.object("Drive") == drive.path && !block.has(udisks::partition) && !inside_encrypted(block)) {
                wholes.append(&block);
            }
        }
        return wholes;
    }

    static bool inside_encrypted(const Block& block) {
        return block.object("CryptoBackingDevice").size() > 1;
    }

    // Every device of the drive: the whole, its partitions, and what is open inside an encrypted one.
    QList<const Block*> devices_of(const Block& whole) const {
        QList<const Block*> devices{&whole};
        for (const Block& block : blocks) {
            if (block.object(udisks::partition, "Table") == whole.path) {
                devices.append(&block);
            }
        }
        // The list grows while it is walked: an encrypted part may hold another.
        for (qsizetype place = 0; place < devices.size(); ++place) {
            for (const Block& block : blocks) {
                if (block.object("CryptoBackingDevice") == devices[place]->path && !devices.contains(&block)) {
                    devices.append(&block);
                }
            }
        }
        return devices;
    }

    // The partitions of the table in the order on the drive; the extended ones too when `with_containers`.
    QList<const Block*> partitions_of(const Block& whole, bool with_containers = false) const {
        QList<const Block*> partitions;
        for (const Block& block : blocks) {
            if (block.object(udisks::partition, "Table") == whole.path &&
                (with_containers || !block.get<bool>(udisks::partition, "IsContainer"))) {
                partitions.append(&block);
            }
        }
        std::ranges::sort(partitions, {},
                          [](const Block* block) { return block->get<quint64>(udisks::partition, "Offset"); });
        return partitions;
    }

    static QStringList media_of(const Block& drive) {
        return drive.get<QStringList>(udisks::drive, "MediaCompatibility")
               << drive.get<QString>(udisks::drive, "Media");
    }

    static bool takes(const Block& drive, QLatin1StringView medium) {
        return std::ranges::any_of(media_of(drive), [&](const QString& name) { return name.startsWith(medium); });
    }

    bool listed(const Block& drive, const Block& whole) const {
        if (!drive.get<bool>(udisks::drive, "MediaAvailable") || whole.get<quint64>("Size") == 0 ||
            whole.get<bool>("HintIgnore") || is_optical(drive) || takes(drive, "floppy"_L1)) {
            return false;
        }
        if (system_drives.contains(drive.path) ||
            std::ranges::any_of(devices_of(whole), [this](const Block* device) { return is_system(*device); })) {
            return false;
        }
        const auto bus = drive.get<QString>(udisks::drive, "ConnectionBus");
        if (bus == "usb"_L1) {
            return drive.get<bool>(udisks::drive, "MediaRemovable") || !on_a_fixed_port(sources.sys, whole.number());
        }
        // A slot of the computer's own. What UDisks calls flash_mmc is a chip on the board.
        return (bus == "sdio"_L1 || takes(drive, "flash"_L1)) && !takes(drive, "flash_mmc"_L1);
    }

    // A medium that cannot be taken out, and nothing UDisks' rules know as a stick or a reader by its name.
    static bool is_disk(const Block& drive) {
        return drive.get<QString>(udisks::drive, "ConnectionBus") == "usb"_L1 &&
               !drive.get<bool>(udisks::drive, "MediaRemovable") && !takes(drive, "thumb"_L1) &&
               !takes(drive, "flash"_L1);
    }

    // Whether the drive has slots for cards; many readers show themselves as a stick.
    bool is_reader(const Block& drive, const Block& whole) const {
        if (drive.get<QString>(udisks::drive, "ConnectionBus") != "usb"_L1 || takes(drive, "flash"_L1)) {
            return true;
        }
        if (takes(drive, "thumb"_L1) || !drive.get<bool>(udisks::drive, "MediaRemovable")) {
            return false;
        }
        const auto since = drive.get<quint64>(udisks::drive, "TimeDetected");
        const auto medium_since = drive.get<quint64>(udisks::drive, "TimeMediaDetected");
        if (medium_since > since + late_medium_microseconds) {
            return true;
        }
        // The name in the hardware database tells a reader that gives itself a stick's or no reader's name.
        if (usb_database_model(sources, whole.number()).contains(reader_database_word, Qt::CaseInsensitive)) {
            return true;
        }
        const auto model = drive.get<QString>(udisks::drive, "Model").toLower();
        return has_neighbour(drive, [](const Block& other) {
                   // Not the CD some sticks pretend to hold.
                   return other.get<bool>(udisks::drive, "MediaRemovable") && !is_optical(other);
               }) ||
               std::ranges::any_of(reader_names, [&](QLatin1StringView name) { return model.contains(name); });
    }

    static bool is_optical(const Block& drive) {
        return drive.get<bool>(udisks::drive, "Optical") || takes(drive, "optical"_L1);
    }

    // Whether another drive on the same USB device, an empty one too, is of that sort.
    bool has_neighbour(const Block& drive, const std::function<bool(const Block&)>& is_such) const {
        const auto sibling_id = drive.get<QString>(udisks::drive, "SiblingId");
        return !sibling_id.isEmpty() && std::ranges::any_of(drives, [&](const Block& other) {
            return other.path != drive.path && other.get<QString>(udisks::drive, "SiblingId") == sibling_id &&
                   is_such(other);
        });
    }

    SwitchOff switch_off(const Block& drive, const Block& whole, bool reader, bool shared) const {
        // Either call names the drive alone, so it would reach the other stick UDisks takes for the same one too.
        if (shared) {
            return SwitchOff::none;
        }
        // Without power a reader is gone until it is plugged in anew, and every other drive on the device with it.
        const bool keep_power = reader || has_neighbour(drive, [](const Block&) { return true; }) ||
                                on_a_fixed_port(sources.sys, whole.number());
        if (drive.get<bool>(udisks::drive, "CanPowerOff") && !keep_power) {
            return SwitchOff::power_off;
        }
        const bool can_eject =
            drive.get<bool>(udisks::drive, "Ejectable") && drive.get<bool>(udisks::drive, "MediaRemovable");
        return can_eject ? SwitchOff::eject_medium : SwitchOff::none;
    }

    // `shared`: the drive has other whole devices.
    FoundDrive found(const Block& drive, const Block& whole, bool shared) const {
        FoundDrive result = found_devices(whole);
        result.drive_path = drive.path;
        result.drive.id = u"%1@%2@%3"_s.arg(drive.path.section(u'/', -1))
                              .arg(drive.get<quint64>(udisks::drive, "TimeMediaDetected"))
                              .arg(whole.path.section(u'/', -1));
        const bool reader = is_reader(drive, whole);
        result.drive.kind = is_disk(drive) ? DriveKind::disk : reader ? DriveKind::card : DriveKind::stick;
        result.drive.maker = drive.get<QString>(udisks::drive, "Vendor").trimmed();
        result.drive.model = drive.get<QString>(udisks::drive, "Model").trimmed();
        result.switch_off = switch_off(drive, whole, reader, shared);
        DriveDetails& details = result.details;
        details.serial = drive.get<QString>(udisks::drive, "Serial").trimmed();
        details.revision = drive.get<QString>(udisks::drive, "Revision").trimmed();
        details.connection = drive.get<QString>(udisks::drive, "ConnectionBus");
        details.removable = drive.get<bool>(udisks::drive, "Removable");
        details.medium_removable = drive.get<bool>(udisks::drive, "MediaRemovable");
        add_usb_facts(details, whole);
        return result;
    }

    // What the USB device says it runs at and is.
    void add_usb_facts(DriveDetails& details, const Block& whole) const {
        const QString usb = usb_device_folder(sources.sys, whole.number());
        if (usb.isEmpty()) {
            return;
        }
        bool known = false;
        const double speed = line_of(usb + "/speed"_L1).toDouble(&known);
        if (known) {
            details.usb_speed = speed;
        }
        details.usb_version = line_of(usb + "/version"_L1);
    }

    FoundDrive found_loop(const Block& loop) const {
        FoundDrive result = found_devices(loop);
        result.drive.id = u"%1@%2"_s.arg(loop.device(), text(loop.get<QByteArray>(udisks::loop, "BackingFile")));
        return result;
    }

    // What the drive's devices tell.
    FoundDrive found_devices(const Block& whole) const {
        FoundDrive result;
        result.whole_path = whole.path;
        const QList<const Block*> devices = devices_of(whole);
        for (const Block* device : devices) {
            result.device_numbers.append(device->number());
            if (!device->mount_points().isEmpty()) {
                result.mounted_paths.append(device->path);
            }
            if (inside_encrypted(*device)) {
                // The innermost first, to be closed first.
                result.opened_paths.prepend(device->object("CryptoBackingDevice"));
            }
        }
        const QList<const Block*> partitions = partitions_of(whole);
        const Block* files = files_among(partitions.isEmpty() ? QList{&whole} : partitions);
        const Block& shown = files != nullptr ? *files : other_among(partitions, whole);

        Drive& drive = result.drive;
        drive.disk_sequence = disk_sequence(sources.sys, whole.number());
        drive.volume_id = shown.get<QString>("IdUUID");
        drive.device = shown.device();
        drive.label = shown.get<QString>("IdLabel");
        drive.size = whole.get<qint64>("Size");
        drive.part_size = shown.get<qint64>("Size");
        drive.file_system = shown.file_system();
        drive.partitions = static_cast<int>(partitions.size());
        drive.other_parts = static_cast<int>(std::ranges::count_if(partitions, [&shown](const Block* part) {
            return part != &shown;
        }));
        // One rule with other_parts: every part but the one shown is another one, also when the whole device is the
        // part shown.
        for (const Block* part : partitions) {
            if (part != &shown) {
                drive.others.append({.label = part->get<QString>("IdLabel"),
                                     .file_system = part->file_system(),
                                     .size = part->get<qint64>("Size")});
            }
        }
        result.mount_points = shown.mount_points();
        drive.mount_point = result.mount_points.value(0);
        drive.write_protected = whole.get<bool>("ReadOnly") || shown.get<bool>("ReadOnly");
        if (shown.has(udisks::file_system)) {
            result.files_path = shown.path;
        }
        drive.marked_active =
            std::ranges::any_of(partitions, [&](const Block* part) { return is_active(whole, *part); });
        const QList<const Block*> all_partitions = partitions_of(whole, true);
        add_layout(result.details, whole, all_partitions, shown);
        const auto at_start = std::ranges::find_if(all_partitions, [](const Block* part) {
            return part->get<qint64>(udisks::partition, "Offset") == partition_start && !part->file_system().isEmpty();
        });
        if (at_start != all_partitions.end()) {
            result.start_path = (*at_start)->path;
        }
        const Verdict verdict = judge(whole, partitions, shown, drive, mounted.value(drive.mount_point).read_only());
        drive.state = verdict.state;
        drive.reason = verdict.reason;
        return result;
    }

    void add_layout(DriveDetails& details, const Block& whole, const QList<const Block*>& partitions,
                    const Block& shown) const {
        details.table = whole.get<QString>(udisks::partition_table, "Type");
        for (const Block* part : partitions) {
            details.partitions.append({.number = static_cast<int>(part->get<uint>(udisks::partition, "Number")),
                                       .device = part->device(),
                                       .offset = part->get<qint64>(udisks::partition, "Offset"),
                                       .size = part->get<qint64>("Size"),
                                       .type = part->get<QString>(udisks::partition, "Type").toLower(),
                                       .label = part->get<QString>("IdLabel"),
                                       .file_system = part->file_system(),
                                       .version = part->get<QString>("IdVersion"),
                                       .active = is_active(whole, *part),
                                       .holds_files = part == &shown && is_fat(shown.file_system())});
        }
        details.version = shown.get<QString>("IdVersion");
        details.mount_options = mounted.value(shown.mount_points().value(0)).text();
    }

    // The FAT or exFAT part; of several the first that is not hidden.
    static const Block* files_among(const QList<const Block*>& parts) {
        const auto holds_files = [](const Block* part) { return is_fat(part->file_system()); };
        auto found = std::ranges::find_if(
            parts, [&](const Block* part) { return holds_files(part) && !part->get<bool>("HintIgnore"); });
        if (found == parts.end()) {
            found = std::ranges::find_if(parts, holds_files);
        }
        return found == parts.end() ? nullptr : *found;
    }

    static const Block& other_among(const QList<const Block*>& partitions, const Block& whole) {
        const auto found =
            std::ranges::find_if(partitions, [](const Block* part) { return !part->file_system().isEmpty(); });
        return found == partitions.end() || !whole.file_system().isEmpty() ? whole : **found;
    }

    static bool is_active(const Block& whole, const Block& part) {
        const auto flags = part.get<quint64>(udisks::partition, "Flags");
        const auto table = whole.get<QString>(udisks::partition_table, "Type");
        return (table == mbr_table_name && (flags & active_in_mbr) != 0) ||
               (table == gpt_table_name && (flags & active_in_gpt) != 0);
    }

    static Verdict judge(const Block& whole, const QList<const Block*>& partitions, const Block& shown,
                         const Drive& drive, bool mounted_read_only) {
        const auto any_part = [&](auto&& holds) { return std::ranges::any_of(partitions, holds); };
        const auto is_image = [](const Block* part) { return part->file_system() == "iso9660"_L1; };
        if (is_image(&whole) || any_part(is_image)) {
            return locked(DriveReason::boot_image);
        }
        if (any_part([](const Block* part) {
                return std::ranges::contains(boot_types, part->get<QString>(udisks::partition, "Type").toLower());
            })) {
            return locked(DriveReason::boot_partition);
        }
        if (!is_fat(shown.file_system())) {
            return locked(shown.file_system().isEmpty() ? DriveReason::no_file_system
                                                        : DriveReason::other_file_system);
        }
        if (drive.write_protected) {
            return locked(DriveReason::write_protected);
        }
        if (mounted_read_only) {
            return locked(DriveReason::mounted_read_only);
        }
        if (drive.marked_active) {
            return {DriveState::warned, DriveReason::active_partition};
        }
        return {};
    }
};

} // namespace

QList<FoundDrive> find_drives(const Objects& objects, const DriveSources& sources) {
    return Finder(objects, sources).find();
}

bool same_medium(const FoundDrive& before, const FoundDrive& now) {
    // The kernel's number alone tells it; the rest is there to doubt it.
    return before.drive.disk_sequence && before.drive.disk_sequence == now.drive.disk_sequence &&
           before.device_numbers.value(0) == now.device_numbers.value(0) && before.drive_path == now.drive_path &&
           before.whole_path == now.whole_path && before.drive.device == now.drive.device &&
           before.drive.size == now.drive.size && before.drive.part_size == now.drive.part_size &&
           before.drive.file_system == now.drive.file_system && before.drive.volume_id == now.drive.volume_id;
}

bool in_use_by_another_device(const FoundDrive& found, const QString& sys) {
    return std::ranges::any_of(found.device_numbers, [&](quint64 number) {
        const QDir holders(sysfs_folder(sys, number) + "/holders"_L1);
        // The cleartext of the drive's own opened encrypted part holds that part too; it is closed by Lock.
        return std::ranges::any_of(holders.entryList(QDir::AllEntries | QDir::NoDotAndDotDot), [&](const QString& holder) {
            const std::optional<quint64> held_by = number_in(holders.filePath(holder) + "/dev"_L1);
            return !held_by || !found.device_numbers.contains(*held_by);
        });
    });
}

} // namespace tidystick
