// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "drive_info.h"

#include "boot_files.h"
#include "drive_contents.h"
#include "drive_texts.h"

#include <QCoreApplication>
#include <QFile>
#include <QLocale>
#include <QStringList>

#include <algorithm>
#include <array>
#include <exception>
#include <span>
#include <utility>

#include <sys/statvfs.h>

namespace tidystick {
namespace {

using namespace Qt::StringLiterals;

// How many kinds of files are listed one by one, and how many folders out of order.
constexpr std::size_t most_endings_listed = 8;
constexpr std::size_t most_folders_listed = 5;

struct Words {
    Q_DECLARE_TR_FUNCTIONS(DriveInfo)
};

QString bytes_text(qint64 bytes) {
    return u"%1 (%2)"_s.arg(size_text(bytes), Words::tr("%1 bytes").arg(QLocale().toString(bytes)));
}

QString yes_no(bool yes) {
    return yes ? Words::tr("yes") : Words::tr("no");
}

QString files_text(int files, std::uintmax_t bytes) {
    return Words::tr("%n file(s), %1", nullptr, files).arg(size_text(static_cast<qint64>(bytes)));
}

// The names of the types of partitions a stick or card has, by the lists of the MBR and the GUID partition table
// (Wikipedia, "Partition type" and "GUID Partition Table"; the three that start a computer are in drives/).
struct TypeName {
    const char* type;
    const char* name;
};

constexpr auto mbr_types = std::to_array<TypeName>({
    {"0x01", QT_TRANSLATE_NOOP("DriveInfo", "FAT12")},
    {"0x04", QT_TRANSLATE_NOOP("DriveInfo", "FAT16, under 32 MB")},
    {"0x05", QT_TRANSLATE_NOOP("DriveInfo", "extended partition")},
    {"0x06", QT_TRANSLATE_NOOP("DriveInfo", "FAT16")},
    {"0x07", QT_TRANSLATE_NOOP("DriveInfo", "NTFS, exFAT or HPFS")},
    {"0x0b", QT_TRANSLATE_NOOP("DriveInfo", "FAT32")},
    {"0x0c", QT_TRANSLATE_NOOP("DriveInfo", "FAT32, LBA")},
    {"0x0e", QT_TRANSLATE_NOOP("DriveInfo", "FAT16, LBA")},
    {"0x0f", QT_TRANSLATE_NOOP("DriveInfo", "extended partition, LBA")},
    {"0x82", QT_TRANSLATE_NOOP("DriveInfo", "Linux swap")},
    {"0x83", QT_TRANSLATE_NOOP("DriveInfo", "Linux")},
    {"0xea", QT_TRANSLATE_NOOP("DriveInfo", "extended boot loader")},
    {"0xef", QT_TRANSLATE_NOOP("DriveInfo", "EFI system")},
});

constexpr auto gpt_types = std::to_array<TypeName>({
    {"c12a7328-f81f-11d2-ba4b-00a0c93ec93b", QT_TRANSLATE_NOOP("DriveInfo", "EFI system")},
    {"ebd0a0a2-b9e5-4433-87c0-68b6b72699c7", QT_TRANSLATE_NOOP("DriveInfo", "basic data (Windows)")},
    {"e3c9e316-0b5c-4db8-817d-f92df00215ae", QT_TRANSLATE_NOOP("DriveInfo", "reserved (Windows)")},
    {"0fc63daf-8483-4772-8e79-3d69d8477de4", QT_TRANSLATE_NOOP("DriveInfo", "Linux file system")},
    {"0657fd6d-a4ab-43c4-84e5-0933c84b4f4f", QT_TRANSLATE_NOOP("DriveInfo", "Linux swap")},
    {"bc13c2ff-59e6-4262-a352-b275fd6f7172", QT_TRANSLATE_NOOP("DriveInfo", "extended boot loader")},
    {"21686148-6449-6e6f-744e-656564454649", QT_TRANSLATE_NOOP("DriveInfo", "BIOS boot")},
});

// "FAT32, LBA (0x0c)"; the type alone where it is not known.
QString type_text(const QString& type, bool gpt) {
    const auto list = gpt ? std::span<const TypeName>(gpt_types) : std::span<const TypeName>(mbr_types);
    const auto found = std::ranges::find_if(list, [&](TypeName known) { return type == QLatin1StringView(known.type); });
    return found == list.end() ? type : u"%1 (%2)"_s.arg(QCoreApplication::translate("DriveInfo", found->name), type);
}

QString table_text(const DriveDetails& details, const Drive& drive) {
    if (details.table == mbr_table_name) {
        return Words::tr("MBR (DOS)");
    }
    if (details.table == gpt_table_name) {
        return Words::tr("GPT");
    }
    if (!details.table.isEmpty()) {
        return details.table;
    }
    if (drive.partitions > 0) {
        return Words::tr("Not known");
    }
    return drive.file_system.isEmpty() ? Words::tr("No partition table")
                                       : Words::tr("None: the file system fills the drive");
}

QString kind_text(DriveKind kind) {
    switch (kind) {
    case DriveKind::stick:
        return Words::tr("Stick");
    case DriveKind::card:
        return Words::tr("Card in a reader");
    case DriveKind::disk:
        break;
    }
    return Words::tr("External hard disk");
}

QString connection_text(const DriveDetails& details) {
    QString bus;
    if (details.connection == "usb"_L1) {
        bus = Words::tr("USB");
    } else if (details.connection == "sdio"_L1) {
        bus = Words::tr("SD card slot");
    } else {
        return details.connection;
    }
    if (!details.usb_speed) {
        return bus;
    }
    const QString speed = Words::tr("%1 Mbit/s").arg(QLocale().toString(*details.usb_speed, 'g'));
    return details.usb_version.isEmpty() ? u"%1, %2"_s.arg(bus, speed)
                                         : Words::tr("%1, %2 (the device says USB %3)").arg(bus, speed, details.usb_version);
}

QString file_system_text(const Drive& drive, const DriveDetails& details) {
    if (drive.file_system.isEmpty()) {
        return Words::tr("None that is known");
    }
    return details.version.isEmpty() ? drive.file_system : u"%1 (%2)"_s.arg(details.version, drive.file_system);
}

QString partition_text(const PartitionInfo& part, const DriveDetails& details) {
    QStringList facts{part.device, Words::tr("%1, from byte %2").arg(size_text(part.size), QLocale().toString(part.offset))};
    if (!part.type.isEmpty()) {
        facts.append(type_text(part.type, details.table == gpt_table_name));
    }
    if (!part.file_system.isEmpty()) {
        facts.append(part.version.isEmpty() ? part.file_system : u"%1 (%2)"_s.arg(part.version, part.file_system));
    }
    if (!part.label.isEmpty()) {
        facts.append(Words::tr("name “%1”").arg(part.label));
    }
    if (part.active) {
        facts.append(Words::tr("marked as the one to start a computer from"));
    }
    if (part.holds_files) {
        facts.append(Words::tr("the one Tidystick shows"));
    }
    return facts.join(u", "_s);
}

QString not_read(ContentsState state) {
    switch (state) {
    case ContentsState::not_open:
        return Words::tr("Not read: the drive is not open");
    case ContentsState::reading:
        return Words::tr("Reading…");
    case ContentsState::unreadable:
    case ContentsState::read:
        break;
    }
    return Words::tr("Not read: it could not be read");
}

InfoSection drive_section(const InfoSubject& subject) {
    const Drive& drive = subject.drive;
    const DriveDetails details = subject.details.value_or(DriveDetails());
    InfoSection section{Words::tr("Drive"), {}};
    const auto add = [&section](const QString& label, const QString& value, bool is_private = false) {
        if (!value.isEmpty()) {
            section.rows.append({label, value, is_private});
        }
    };
    add(Words::tr("Name"), drive.label.isEmpty() ? Words::tr("None") : drive.label);
    add(Words::tr("Maker"), drive.maker);
    add(Words::tr("Model"), drive.model);
    add(Words::tr("Revision"), details.revision);
    add(Words::tr("Serial number"), details.serial, true);
    add(Words::tr("Counted as"), Words::tr("%1 (a guess from the device's signs)").arg(kind_text(drive.kind)));
    add(Words::tr("Size"), bytes_text(drive.size));
    if (drive.free_space) {
        add(Words::tr("Used"), bytes_text(drive.part_size - *drive.free_space));
        add(Words::tr("Free"), bytes_text(*drive.free_space));
    } else {
        add(Words::tr("Used and free"), drive.mount_point.isEmpty() ? not_read(ContentsState::not_open)
                                                                     : Words::tr("Not known yet"));
    }
    add(Words::tr("Connection"), connection_text(details));
    add(Words::tr("Device"), drive.device);
    // What the drives library did not describe is not told as "no".
    if (subject.details) {
        add(Words::tr("Removable"), Words::tr("device: %1, medium: %2")
                                        .arg(yes_no(details.removable), yes_no(details.medium_removable)));
    }
    const QString read_only = Words::tr("device: %1").arg(yes_no(drive.write_protected));
    if (!subject.details || drive.mount_point.isEmpty()) {
        add(Words::tr("Read-only"), subject.details ? Words::tr("%1, as opened: not open").arg(read_only) : read_only);
    } else {
        add(Words::tr("Read-only"),
            Words::tr("%1, as opened: %2").arg(read_only, yes_no(details.mount_options.split(u',').contains(u"ro"_s))));
    }
    return section;
}

InfoSection layout_section(const InfoSubject& subject) {
    const Drive& drive = subject.drive;
    const DriveDetails details = subject.details.value_or(DriveDetails());
    InfoSection section{Words::tr("Partitions and file system"), {}};
    section.rows.append({Words::tr("Partition table"), subject.details ? table_text(details, drive) : Words::tr("Not known"), false});
    for (const PartitionInfo& part : details.partitions) {
        section.rows.append({Words::tr("Partition %1").arg(part.number), partition_text(part, details), false});
    }
    section.rows.append({Words::tr("File system"), file_system_text(drive, details), false});
    if (!drive.volume_id.isEmpty()) {
        section.rows.append({Words::tr("Volume ID"), drive.volume_id, false});
    }
    const bool open = !drive.mount_point.isEmpty();
    const bool fat = nameable_file_system(drive.file_system).has_value();
    if (fat) {
        // The system is not asked before the free space is known, as it then counts the free clusters.
        const QString unknown = !open                   ? not_read(ContentsState::not_open)
                                : subject.cluster_failed ? not_read(ContentsState::unreadable)
                                                         : Words::tr("Not known yet");
        section.rows.append({Words::tr("Cluster size"),
                             subject.cluster_bytes ? bytes_text(static_cast<qint64>(*subject.cluster_bytes)) : unknown,
                             false});
    }
    section.rows.append({Words::tr("Open at"), open ? drive.mount_point : Words::tr("Not open"), false});
    if (open) {
        section.rows.append({Words::tr("Options of the opening"), details.mount_options, false});
    }
    return section;
}

InfoSection contents_section(const InfoSubject& subject) {
    InfoSection section{Words::tr("Contents"), {}};
    if (subject.state != ContentsState::read) {
        section.rows.append({Words::tr("Files and folders"), not_read(subject.state), false});
        return section;
    }
    const ContentsReport& report = subject.facts.report;
    section.rows.append({Words::tr("Files"), files_text(report.files, report.bytes), false});
    section.rows.append({Words::tr("Folders"), QLocale().toString(report.folders), false});
    if (report.unreadable_folders > 0) {
        section.rows.append({Words::tr("Folders not read"),
                             Words::tr("%n folder(s) could not be listed", nullptr, report.unreadable_folders), false});
    }
    for (std::size_t at = 0; at < std::min(report.types.size(), most_endings_listed); ++at) {
        const FileType& type = report.types[at];
        section.rows.append({type.ending.isEmpty() ? Words::tr("No ending") : u'.' + type.ending,
                             files_text(type.files, type.bytes), false});
    }
    if (report.types.size() > most_endings_listed) {
        const auto others = std::span<const FileType>(report.types).subspan(most_endings_listed);
        int files = 0;
        std::uintmax_t bytes = 0;
        for (const FileType& type : others) {
            files += type.files;
            bytes += type.bytes;
        }
        section.rows.append({Words::tr("%n more ending(s)", nullptr, static_cast<int>(others.size())), files_text(files, bytes), false});
    }
    if (report.trash.empty()) {
        section.rows.append({Words::tr("Trash"), Words::tr("None"), false});
    }
    for (const TrashFolder& trash : report.trash) {
        section.rows.append({Words::tr("Trash"), u"%1: %2"_s.arg(trash.name, files_text(trash.files, trash.bytes)), false});
    }
    section.rows.append({Words::tr("Folders in name order"),
                         Words::tr("%L1 of %L2 that hold two entries or more")
                             .arg(report.folders_in_order)
                             .arg(report.ordered_folders),
                         false});
    for (std::size_t at = 0; at < std::min(report.unordered.size(), most_folders_listed); ++at) {
        const UnorderedFolder& folder = report.unordered[at];
        section.rows.append({Words::tr("Not in order"),
                             Words::tr("%1: %2 of %3 entries out of place")
                                 // All at once: the folder's name may hold a "%2" of its own.
                                 .arg(folder.path, QLocale().toString(folder.out_of_place), QLocale().toString(folder.entries)),
                             false});
    }
    if (report.unordered.size() > most_folders_listed) {
        section.rows.append({Words::tr("Not in order"),
                             Words::tr("%n more folder(s)", nullptr, static_cast<int>(report.unordered.size() - most_folders_listed)),
                             false});
    }
    return section;
}

QString state_word(DriveState state) {
    switch (state) {
    case DriveState::usable:
        return Words::tr("Usable");
    case DriveState::warned:
        return Words::tr("Warned: it may be changed after the reason is read");
    case DriveState::locked:
        break;
    }
    return Words::tr("Locked: it is not changed");
}

InfoSection state_section(const InfoSubject& subject) {
    Drive drive = subject.drive;
    // A drive whose files tell that it starts a computer is left alone, whatever its partitions say.
    if (subject.state == ContentsState::read && subject.facts.boot_file && drive.state != DriveState::locked) {
        drive.state = DriveState::locked;
        drive.reason = DriveReason::boot_partition;
    }
    // Not every file could be read, so what the drive's files say of it is not known. A drive that is not locked is
    // FAT or exFAT already, so the file system need not be asked.
    const bool incomplete = subject.state == ContentsState::read && drive.state != DriveState::locked &&
                            (subject.facts.boot_file_unknown || subject.facts.report.unreadable_folders > 0);
    InfoSection section{Words::tr("State"), {}};
    section.rows.append({Words::tr("State"), incomplete ? Words::tr("Not known: not all of its files could be read")
                                                        : state_word(drive.state),
                         false});
    const QString reason = incomplete ? QString() : reason_text(drive);
    if (!reason.isEmpty()) {
        section.rows.append({Words::tr("Reason"), reason, false});
    }
    section.rows.append({Words::tr("Partition marked to start a computer"), yes_no(drive.marked_active), false});
    if (subject.state == ContentsState::read) {
        const auto& boot = subject.facts.boot_file;
        section.rows.append({Words::tr("File that starts a computer"),
                             subject.facts.boot_file_unknown ? not_read(ContentsState::unreadable)
                             : boot                          ? QFile::decodeName(boot->c_str())
                                                             : Words::tr("None found"),
                             false});
        section.rows.append({Words::tr("Left by an interrupted run"), yes_no(subject.facts.unfinished), false});
    } else {
        section.rows.append({Words::tr("File that starts a computer"), not_read(subject.state), false});
    }
    return section;
}

QString escaped(const QString& text) {
    return text.toHtmlEscaped();
}

} // namespace

std::optional<ContentsFacts> read_facts(const std::filesystem::path& root, const std::stop_token& stop) {
    try {
        const DriveContents contents = read_contents(root, stop, true);
        ContentsFacts facts{.report = report_on(contents), .unfinished = contents.unfinished};
        try {
            facts.boot_file = find_boot_file(root);
        } catch (const std::exception&) {
            facts.boot_file_unknown = true;
        }
        return facts;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<std::uintmax_t> read_cluster_bytes(const std::filesystem::path& root) {
    struct statvfs space{};
    if (statvfs(root.c_str(), &space) != 0) {
        return std::nullopt;
    }
    return space.f_bsize;
}

QList<InfoSection> info_sections(const InfoSubject& subject) {
    return {drive_section(subject), layout_section(subject), contents_section(subject), state_section(subject)};
}

QString info_text(const QList<InfoSection>& sections) {
    QStringList blocks;
    for (const InfoSection& section : sections) {
        QStringList lines{section.title};
        for (const InfoRow& row : section.rows) {
            if (!row.private_data) {
                lines.append(u"  %1: %2"_s.arg(row.label, row.value));
            }
        }
        blocks.append(lines.join(u'\n'));
    }
    return blocks.join(u"\n\n"_s) + u'\n';
}

QString info_html(const QList<InfoSection>& sections, int padding) {
    // One table, so that the labels of every section stand in one column.
    QString html = u"<table cellspacing=\"0\" cellpadding=\"%1\">"_s.arg(padding);
    for (const InfoSection& section : sections) {
        html += u"<tr><td colspan=\"2\"><h3>%1</h3></td></tr>"_s.arg(escaped(section.title));
        for (const InfoRow& row : section.rows) {
            const QString note = row.private_data ? u" <i>%1</i>"_s.arg(escaped(Words::tr("(the Copy button leaves it out)"))) : QString();
            html += u"<tr><td valign=\"top\">%1</td><td>%2%3</td></tr>"_s.arg(escaped(row.label), escaped(row.value), note);
        }
    }
    return html + u"</table>"_s;
}

} // namespace tidystick
