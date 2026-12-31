// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The USB sticks and memory cards in the computer, found through UDisks: what they are, whether Tidystick may change
// them, opening, ejecting and erasing them. The system's own disk, /boot, its EFI partition and internal disks are never
// listed. Everything runs on the thread of the Drives object, which needs a running event loop; nothing blocks it.
#pragma once

#include "preparation.h"

#include <QDBusConnection>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

namespace tidystick {

// A card in a USB reader is told from a stick by signs only: for an icon or a word, nothing that must be right.
enum class DriveKind {
    stick,
    card,
    disk, // an external hard disk or SSD, or a stick that says it is one
};

enum class DriveState {
    usable,
    warned, // may be changed after the user has read the reason
    locked, // must not be changed, no way round it
};

// Why a drive is not plainly usable. Of several reasons the one no unlocking takes away comes first, as listed here.
enum class DriveReason {
    none,
    boot_image,        // locked: an ISO 9660 image, so an installer or a live system
    boot_partition,    // locked: holds a partition made for starting a computer
    other_file_system, // locked: no FAT or exFAT part, but something else (file_system; encrypted: "crypto_LUKS")
    no_file_system,    // locked: empty or not readable
    write_protected,   // locked: the device takes no writes; on a card, its lock slider
    mounted_read_only, // locked: the device takes writes but is open read-only: damaged, or opened so by someone
    active_partition,  // warned: marked as the one to start a computer from
};

// A partition that is not the one with the files.
struct OtherPart {
    QString label;
    QString file_system;
    qint64 size = 0;

    bool operator==(const OtherPart&) const = default;
};

struct FreeSpace {
    qint64 bytes = 0;
    // What the file system gives out at once, for a file of one byte too.
    qint64 cluster_bytes = 0;

    bool operator==(const FreeSpace&) const = default;
};

struct Drive {
    // Names this drive with this medium in it, as far as UDisks saw them come: another card in the same reader gets
    // another id, and so does each of two sticks UDisks takes for one drive. A card swapped faster than UDisks looks, and
    // a stick that takes the place of one of two such sticks, keep it: disk_sequence and volume_id tell those. It stays
    // over a restart of UDisks when the kernel tells that nothing was taken out or changed meanwhile.
    QString id;
    // The kernel's number for the whole device with this medium in it: counted up for every new device and at every
    // change of the medium the kernel notices, never given twice until the computer starts anew. It may rise for a medium
    // that stayed in as well, so another one alone does not tell another medium. None before Linux 5.15.
    std::optional<quint64> disk_sequence;
    // The number written into the file system when it was made; a copied card has the same one. Empty without one.
    QString volume_id;
    DriveKind kind = DriveKind::stick;
    // The part with the files ("/dev/sdb1"), else the whole drive ("/dev/sdb").
    QString device;
    // The name the user gave it; may be empty. Maker and model may be empty too, most often for a card.
    QString label;
    QString maker;
    QString model;
    // Bytes: the whole drive, its part with the files, and what is free there, known some time after it was mounted.
    qint64 size = 0;
    qint64 part_size = 0;
    std::optional<FreeSpace> free_space;
    // As UDisks names it: "vfat" (every FAT), "exfat", "ntfs", "ext4", "iso9660"...; empty when there is none.
    QString file_system;
    // How many partitions; 0 when the file system fills the drive without a partition table. Only `device` is changed.
    int partitions = 0;
    // How many other partitions there are, with a file system or without one.
    int other_parts = 0;
    // All other partitions, in their order; none when the part shown is the only one.
    QList<OtherPart> others;
    // Empty while not mounted, and while old_mount.
    QString mount_point;
    // Mounted since before disk_sequence rose, so the mount may still show the medium before: mount() closes it and opens
    // the drive anew.
    bool old_mount = false;
    DriveState state = DriveState::locked;
    DriveReason reason = DriveReason::no_file_system;
    // Whatever the reason says: the device takes no writes; a partition is marked as the one to start a computer from.
    bool write_protected = false;
    bool marked_active = false;

    bool operator==(const Drive&) const = default;
};

// A partition of the drive, as the table tells.
struct PartitionInfo {
    int number = 0;
    // "/dev/sdb1".
    QString device;
    // Bytes.
    qint64 offset = 0;
    qint64 size = 0;
    // As UDisks tells it: "0x0c" in an MBR table, a GUID in lower case in a GPT.
    QString type;
    QString label;
    // As UDisks names it ("vfat", "exfat", "ext4"); empty when there is none, or it is not known.
    QString file_system;
    // What the file system says it is: "FAT32", "FAT16", "FAT12"; exFAT's revision.
    QString version;
    // Marked as the one to start a computer from.
    bool active = false;
    // The part Tidystick shows and changes.
    bool holds_files = false;

    bool operator==(const PartitionInfo&) const = default;
};

// What a technical person may want to know of a drive, none of it needed to use it. Read from what UDisks and sysfs say
// already; reading it asks nothing of the drive.
struct DriveDetails {
    // May be empty; never copied anywhere by Tidystick unless the user does so.
    QString serial;
    QString revision;
    // As UDisks names the bus: "usb", "sdio"; empty for a file made into a drive.
    QString connection;
    // What the USB port negotiated, in Mbit/s, and what the device says its USB version is ("2.10"); none when it is not on
    // USB.
    std::optional<double> usb_speed;
    QString usb_version;
    // The device, and the medium in it, can be taken out.
    bool removable = false;
    bool medium_removable = false;
    // The table's type as UDisks names it ("dos" for MBR, "gpt"); empty without a table.
    QString table;
    // In the order of the drive; empty without a table.
    QList<PartitionInfo> partitions;
    // Of the part with the files.
    QString version;
    // The options of its mount, as the system lists them; empty while it is not mounted.
    QString mount_options;

    bool operator==(const DriveDetails&) const = default;
};

enum class DriveError {
    gone,           // no such drive any more: unplugged, or another card in its place
    locked,         // mount(): the drive's state is locked; prepare(): it takes no writes, or is a loop device;
                    // rename(): also anything but usable, or a file system that is not FAT or exFAT
    changed,        // prepare(), rename(): no longer as it was when the user said yes; nothing was erased
    untouched,      // prepare(), rename(): failed before anything was erased or changed
    bad_name,       // rename(): the name does not fit the file system; nothing was changed
    no_tool,        // prepare(): the system lacks the program that makes this file system; nothing was erased
    busy,           // a program has files open on it, or the same drive is being mounted or ejected already
    system_use,     // the system itself holds a part of it (a volume group or a RAID set), not a program with windows
    other_user,     // mounted by another user of this computer, or so that this one may not write
    not_allowed,    // the system refused, or the user did not give the password
    cancelled,      // the user closed the password question
    damaged,        // mount(): the file system could not be opened
    no_driver,      // mount(): the running system does not know this kind of file system, damaged or not
    no_service,     // UDisks does not run, went away, or answers too late again and again
    failed,         // anything else
};

enum class DriveService {
    starting, // not asked yet or not answered yet: list() is empty
    ready,
    missing,  // UDisks does not run: list() is empty; becomes ready by itself when it starts, and is asked again a few
              // times, which starts it where the system can
};

// What the drives are read from; another than the default is for tests.
struct DriveSources {
    static constexpr std::chrono::seconds usual_patience{10};
    static constexpr std::chrono::seconds usual_absence{10};
    static constexpr std::chrono::seconds usual_settling{1};

    QDBusConnection bus = QDBusConnection::systemBus();
    QString sys = QStringLiteral("/sys");
    QString mounts = QStringLiteral("/proc/self/mountinfo");
    // The kinds of file systems the running kernel can open.
    QString file_systems = QStringLiteral("/proc/filesystems");
    // Where udev keeps its records of the devices, which carry the USB id's name from the hardware database.
    QString udev_data = QStringLiteral("/run/udev/data");
    // Both are called on threads of their own.
    // The free bytes of a mounted file system, nothing when they cannot be read.
    std::function<std::optional<FreeSpace>(const QString& mount_point)> space;
    // Whether this user may write there, whatever the mount's read-only flag.
    std::function<std::optional<bool>(const QString& mount_point)> open_to_user;
    // How long a drive may take over either question before an eject, prepare or rename goes on without the answer;
    // a mount that gets no answer in time is read again and reported mounted if it is, listed read-only until the
    // answer comes -- read-only itself comes from mountinfo, which never blocks, so a missing answer cannot hide it.
    std::chrono::milliseconds patience = usual_patience;
    // How long UDisks may be away before it is asked again, as any call starts it: an update of its package, which stops
    // it for a moment, is left in peace. Each of the few further tries waits twice as long as the one before.
    std::chrono::milliseconds absence = usual_absence;
    // Between the tries to open a drive anew after its old mount: until then the kernel may not have read the partition
    // table again, or somebody still reads from the old mount.
    std::chrono::milliseconds settling = usual_settling;
    // Whether the system may ask the user for a password where a call needs one.
    bool may_ask = true;
    // Loop devices ("/dev/loop9") to list as sticks; prepare() refuses them.
    QStringList loop_devices;
};

class DrivesPrivate;

// The drives as the window sees them: Drives, or a stand-in in tests.
class DriveSource : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    // In the order plugged in. Cheap; as of the last changed().
    [[nodiscard]] virtual QList<Drive> list() const = 0;
    [[nodiscard]] virtual DriveService service() const = 0;
    // What was read with the list, of a drive that is listed; a source that reads no more than the list says so.
    [[nodiscard]] virtual std::optional<DriveDetails> details(const QString& id) const {
        Q_UNUSED(id)
        return std::nullopt;
    }

    // Reads everything again, for what no signal tells: free space after writing. changed() follows when it differs.
    virtual void refresh() = 0;
    // Opens the drive: mounted() or mount_failed() follows, never before mount() has returned. A drive mounted already
    // is left as it is, and only then is it known whether this user may write to it; when that answer takes longer
    // than DriveSources::patience, the mount is still reported, and the drive is listed read-only until it comes.
    virtual void mount(const QString& id) = 0;
    // Unmounts every part of the drive and, where it can, powers it off (a card: ejects it): ejected(), safe to unplug,
    // or eject_failed() follows, never before eject() has returned. Allowed on a locked drive. Takes as long as the
    // stick needs to write what is still in memory, up to minutes.
    virtual void eject(const QString& id) = 0;
    // Erases the whole drive, whatever its state: one partition with one empty file system on it (preparation.h).
    // prepared() or prepare_failed() follows, never before prepare() has returned. `seen` is the drive as the user saw
    // it when he said yes: one that differs in anything but its mounting is left as it is (DriveError::changed, gone).
    // Not mounted afterwards, unless another program does so. After gone, no_service and failed what was on it may be
    // lost; after any other failure it is not.
    virtual void prepare(const Drive& seen, const Preparation& preparation) = 0;
    // Changes the name of the part with the files, which holds FAT or exFAT, and nothing else on the drive: renamed() or
    // rename_failed() follows, never before rename() has returned. `seen` is the drive as the user saw it, `label` a name
    // as fitted_label() gives it (empty: no name). Only a drive that is usable is renamed (never a warned or locked one:
    // a medium that starts a computer may be found by its name), and one that differs from `seen` in anything but its
    // mounting is left as it is (DriveError::changed, gone). Its part with the files is unmounted for it, as a FAT drive
    // changed under a mounted file system can lose the new name again; the other parts stay as they are. It stays
    // unmounted, unless another program mounts it.
    virtual void rename(const Drive& seen, const QString& label) = 0;

signals:
    // list() or service() changed.
    void changed();
    void mounted(const QString& id, const QString& mount_point);
    void mount_failed(const QString& id, tidystick::DriveError error);
    void ejected(const QString& id);
    void eject_failed(const QString& id, tidystick::DriveError error);
    void prepared(const QString& id);
    void prepare_failed(const QString& id, tidystick::DriveError error);
    void renamed(const QString& id);
    void rename_failed(const QString& id, tidystick::DriveError error);
};

// The computer's own, through UDisks.
class Drives : public DriveSource {
    Q_OBJECT

public:
    explicit Drives(QObject* parent = nullptr);
    explicit Drives(DriveSources sources, QObject* parent = nullptr);
    ~Drives() override;
    Q_DISABLE_COPY_MOVE(Drives)

    [[nodiscard]] QList<Drive> list() const override;
    [[nodiscard]] DriveService service() const override;
    [[nodiscard]] std::optional<DriveDetails> details(const QString& id) const override;
    void refresh() override;
    void mount(const QString& id) override;
    void eject(const QString& id) override;
    void prepare(const Drive& seen, const Preparation& preparation) override;
    void rename(const Drive& seen, const QString& label) override;

private:
    std::unique_ptr<DrivesPrivate> d;
};

} // namespace tidystick
