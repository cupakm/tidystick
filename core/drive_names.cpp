// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "drive_names.h"

#include "boot_files.h"
#include "set_order.h"

#include <QChar>
#include <QFile>
#include <QRegularExpression>
#include <QStringView>

#include <algorithm>

namespace tidystick {
namespace {

// Microsoft's FAT and exFAT specifications: a long name's length and the characters it may not hold.
constexpr qsizetype longest_name = 255;
constexpr char16_t first_printable = 0x20;
constexpr char16_t delete_character = 0x7f;
constexpr QStringView forbidden = u"\"*/:<>?\\|";
constexpr QChar stand_in = u'_';
// A file's ending is kept when its name is cut; a longer one is no ending.
constexpr qsizetype longest_ending = 16;
constexpr int first_copy_number = 2;

bool is_allowed(QChar character) {
    return character.unicode() >= first_printable && character.unicode() != delete_character &&
           character != QChar::ReplacementCharacter && !forbidden.contains(character);
}

bool is_bad_end(QChar character) {
    return character == u'.' || character == u' ';
}

bool is_name_of_copying(const std::string& name) {
    return name == unfinished_copy || name == copy_folder || std::ranges::contains(rescue_folders, name);
}

bool is_reserved(const QString& name, const Place& place) {
    const std::string text = name.toUpper().toStdString();
    return text == first_work_folder || text == second_work_folder || is_plug(text) ||
           (place.path.isEmpty() && is_name_of_copying(text)) || is_trash(name, place) ||
           (!place.folder && is_boot_file(place.path + QStringList{name}));
}

// Cut before the ending, never between the two halves of a character.
QString cut_to(const QString& name, qsizetype most, bool folder) {
    if (name.size() <= most) {
        return name;
    }
    const QString ending = folder ? QString() : ending_of(name);
    QString stem = name.first(most - ending.size());
    if (stem.back().isHighSurrogate()) {
        stem.chop(1);
    }
    while (!stem.isEmpty() && is_bad_end(stem.back())) {
        stem.chop(1);
    }
    return stem + ending;
}

} // namespace

NameFault fault_in(const QString& name, const Place& place) {
    if (name.isEmpty()) {
        return NameFault::empty;
    }
    if (!std::ranges::all_of(name, is_allowed)) {
        return NameFault::character;
    }
    if (is_bad_end(name.back())) {
        return NameFault::end;
    }
    if (name.size() > longest_name) {
        return NameFault::too_long;
    }
    return is_reserved(name, place) ? NameFault::reserved : NameFault::none;
}

QString name_for_drive(const QString& name, const Place& place) {
    QString fitting = name;
    for (QChar& character : fitting) {
        if (!is_allowed(character)) {
            character = stand_in;
        }
    }
    while (!fitting.isEmpty() && is_bad_end(fitting.back())) {
        fitting.chop(1);
    }
    if (fitting.isEmpty()) {
        fitting = stand_in;
    }
    fitting = cut_to(fitting, longest_name, false);
    return is_reserved(fitting, place) ? cut_to(fitting, longest_name - 1, true) + stand_in : fitting;
}

bool is_trash(const QString& name, const Place& place) {
    static const QRegularExpression trash_name(QStringLiteral("^\\.Trash(-\\d+)?$"));
    return place.folder && place.path.isEmpty() && trash_name.match(name).hasMatch();
}

QString name_key(const QString& name) {
    QString key = name;
    std::ranges::transform(key, key.begin(), [](QChar character) { return character.toUpper(); });
    return key;
}

QString name_key(const std::string& name) {
    return name_key(QFile::decodeName(name.c_str()));
}

QString ending_of(const QString& name) {
    const qsizetype dot = name.lastIndexOf(u'.');
    return dot > 0 && name.size() - dot <= longest_ending ? name.sliced(dot) : QString();
}

QString free_name(const QString& name, bool folder, const std::function<bool(const QString&)>& is_taken) {
    QString candidate = name;
    const QString ending = folder ? QString() : ending_of(name);
    const QString stem = name.chopped(ending.size());
    for (int number = first_copy_number; is_taken(candidate); ++number) {
        const QString mark = QStringLiteral(" (%1)").arg(number);
        candidate = cut_to(stem, longest_name - mark.size() - ending.size(), true) + mark + ending;
    }
    return candidate;
}

} // namespace tidystick
