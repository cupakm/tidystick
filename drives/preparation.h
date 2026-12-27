// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What a drive is made into for a player: an MBR table with one partition, one empty file system on it.
#pragma once

#include <QLatin1StringView>
#include <QString>

#include <QtTypes>

#include <optional>

namespace tidystick {

enum class FileSystemKind {
    fat,   // FAT32, below 512 MiB FAT16: what mkfs.fat chooses by itself
    exfat, // for files over 4 GiB
};

// What UDisks calls them, in a drive's file system and in the calls that make one: every FAT is "vfat".
inline constexpr QLatin1StringView fat_name("vfat");
inline constexpr QLatin1StringView exfat_name("exfat");
// And its names for the kinds of partition tables.
inline constexpr QLatin1StringView mbr_table_name("dos");
inline constexpr QLatin1StringView gpt_table_name("gpt");

struct Preparation {
    FileSystemKind file_system = FileSystemKind::fat;
    // As prepared_label() gives it; may be empty.
    QString label;
};

// FAT's and exFAT's limit (fatgen103, "BPB_VolLab"; exFAT specification 7.3).
inline constexpr qsizetype longest_label = 11;

// The text itself, or the nearest one that every FAT takes as a drive's name: capital letters without accents, digits,
// spaces and the signs a FAT name may have.
[[nodiscard]] QString prepared_label(const QString& text);

// The file system of a drive Tidystick can use, and whose name can be changed in place, from UDisks' name for it; nothing
// for the others.
[[nodiscard]] std::optional<FileSystemKind> nameable_file_system(const QString& udisks_name);

// The nearest name of the given file system that a drive can take, for a name that is changed on a drive that is made
// already. FAT: as prepared_label(). exFAT keeps its letters, accents and any script, and loses what a name may not hold
// (the invalid characters of exFAT specification 7.7.3, Table 35); at most 11 UTF-16 characters (7.3.2). May be empty.
[[nodiscard]] QString fitted_label(const QString& text, FileSystemKind file_system);

// Where the one partition starts, in bytes, as partitions do on every drive that comes with one.
inline constexpr qint64 partition_start = 1024LL * 1024;

// Where the one partition lies, in bytes, and its type in the MBR table.
struct PreparedPartition {
    qint64 start = 0;
    // 0: to the drive's end.
    qint64 size = 0;
    QString type;

    bool operator==(const PreparedPartition&) const = default;
};

// A drive over 2 TiB is used up to there: an MBR table reaches no further.
[[nodiscard]] PreparedPartition prepared_partition(qint64 drive_size, FileSystemKind file_system);

} // namespace tidystick
