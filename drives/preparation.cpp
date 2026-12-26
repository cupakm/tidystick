// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "preparation.h"

namespace tidystick {

using namespace Qt::StringLiterals;

namespace {

constexpr qint64 mebibyte = 1024LL * 1024;
// Where partitions start on every drive that comes with one.
constexpr qint64 partition_start = mebibyte;
// An MBR entry counts 512-byte sectors in 32 bits; the last whole mebibyte before that end.
constexpr qint64 mbr_reach = (2LL * 1024 * 1024 * mebibyte) - mebibyte;
// From here on mkfs.fat makes FAT32.
constexpr qint64 fat32_from = 512 * mebibyte;

// The types of partitions read by logical block addresses.
constexpr auto fat16_type = "0x0e"_L1;
constexpr auto fat32_type = "0x0c"_L1;
constexpr auto exfat_type = "0x07"_L1;

// What a short FAT name may hold (fatgen103, "Short Directory Entries"), and the space.
bool in_label(QChar character) {
    constexpr QStringView signs = u" $%\'-_@~`!(){}^#&";
    return (character >= u'A' && character <= u'Z') || (character >= u'0' && character <= u'9') ||
           signs.contains(character);
}

// Table 35 of the exFAT specification, besides the control codes below a space.
bool is_invalid_in_exfat(QChar character) {
    constexpr QStringView signs = u"\"*/:<>?\\|";
    return character.unicode() < u' ' || signs.contains(character);
}

// Where a character of the text may not be cut off from the one before it.
bool is_second_half(QStringView text, qsizetype index) {
    return text[index].isLowSurrogate() && index > 0 && text[index - 1].isHighSurrogate();
}

} // namespace

QString prepared_label(const QString& text) {
    // Accents come apart from their letters, and are left out with everything else a name may not hold.
    const QString apart = text.normalized(QString::NormalizationForm_KD).toUpper();
    QString label;
    for (const QChar character : apart) {
        if (in_label(character)) {
            label += character;
        }
    }
    return label.trimmed().left(longest_label).trimmed();
}

std::optional<FileSystemKind> nameable_file_system(const QString& udisks_name) {
    if (udisks_name == fat_name) {
        return FileSystemKind::fat;
    }
    if (udisks_name == exfat_name) {
        return FileSystemKind::exfat;
    }
    return std::nullopt;
}

QString fitted_label(const QString& text, FileSystemKind file_system) {
    if (file_system == FileSystemKind::fat) {
        return prepared_label(text);
    }
    QString label;
    const QString composed = text.normalized(QString::NormalizationForm_C);
    for (qsizetype index = 0; index < composed.size(); ++index) {
        const QChar character = composed[index];
        // Only whole pairs: a half of one is no character.
        if (character.isHighSurrogate() && index + 1 < composed.size() && composed[index + 1].isLowSurrogate()) {
            label += character;
            label += composed[++index];
        } else if (!character.isSurrogate() && !is_invalid_in_exfat(character)) {
            label += character;
        }
    }
    label = label.trimmed();
    if (label.size() > longest_label) {
        label.truncate(is_second_half(label, longest_label) ? longest_label - 1 : longest_label);
    }
    return label.trimmed();
}

PreparedPartition prepared_partition(qint64 drive_size, FileSystemKind file_system) {
    const bool too_large = drive_size > mbr_reach;
    const qint64 size = (too_large ? mbr_reach : drive_size) - partition_start;
    const QLatin1StringView type = file_system == FileSystemKind::exfat ? exfat_type
                                   : size < fat32_from                  ? fat16_type
                                                                        : fat32_type;
    return {.start = partition_start, .size = too_large ? size : 0, .type = type};
}

} // namespace tidystick
