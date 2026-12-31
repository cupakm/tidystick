// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "drive_texts.h"

#include <QApplication>
#include <QCoreApplication>
#include <QLocale>
#include <QStringList>
#include <QStyle>
#include <QTextDocument>

#include <algorithm>
#include <limits>

namespace tidystick {
namespace {

constexpr qsizetype names_in_a_text = 3;
// The units of the free space (QLocale::DataSizeSIFormat): powers of 1000. Below `ten_units` of a unit a size keeps one
// decimal, counted in tenths of the unit.
constexpr std::uintmax_t unit_step = 1000;
constexpr std::uintmax_t tenths_a_unit = 10;
constexpr std::uintmax_t ten_units = 10;
// Qt's largest unit is the exabyte, and its sizes are signed.
constexpr std::uintmax_t largest_size = std::numeric_limits<qint64>::max();

QString translated(const char* text) {
    return QCoreApplication::translate("DriveTexts", text);
}

QString active_partition_text() {
    return translated(QT_TRANSLATE_NOOP("DriveTexts", "It is marked as one that starts a computer. If it does, "
                                                      "changing it could break that."));
}

// As UDisks names what a password opens.
bool is_encrypted(const Drive& drive) {
    return drive.file_system == QLatin1StringView("crypto_LUKS") || drive.file_system == QLatin1StringView("BitLocker");
}

} // namespace

QString size_text(qint64 bytes) {
    return QLocale().formattedDataSize(bytes, 1, QLocale::DataSizeSIFormat);
}

// Rounded here, in whole bytes, and handed to Qt as a count it prints as it is: Qt would show 999.6 kB as "1000 kB",
// and its rounding of a half depends on how the double holds it.
QString file_size_text(std::uintmax_t bytes) {
    const std::uintmax_t size = std::min(bytes, largest_size);
    const auto shown = [](std::uintmax_t count, int decimals) {
        return QLocale().formattedDataSize(static_cast<qint64>(count), decimals, QLocale::DataSizeSIFormat);
    };
    if (size < unit_step) {
        return shown(size, 0);
    }
    std::uintmax_t unit = unit_step;
    while (size / unit >= unit_step && unit <= largest_size / unit_step) {
        unit *= unit_step;
    }
    // A half rounded up, in tenths and in units; nothing here can pass the largest size.
    const std::uintmax_t whole = size / unit;
    const std::uintmax_t rest = size % unit;
    const std::uintmax_t tenth = unit / tenths_a_unit;
    const std::uintmax_t tenths = whole * tenths_a_unit + rest / tenth + (rest % tenth >= tenth - rest % tenth ? 1 : 0);
    if (tenths < ten_units * tenths_a_unit) {
        return shown(tenths * tenth, 1);
    }
    const std::uintmax_t units = whole + (rest >= unit - rest ? 1 : 0);
    // 999.5 kB and more is 1.0 MB.
    return units < unit_step ? shown(units * unit, 0) : shown(unit * unit_step, 1);
}

QString maker_and_model(const Drive& drive) {
    return QStringList{drive.maker, drive.model}.join(u' ').simplified();
}

QString drive_word(const Drive& drive) {
    QString name = drive.label;
    if (name.isEmpty()) {
        name = maker_and_model(drive);
    }
    if (name.isEmpty()) {
        name = drive.kind == DriveKind::disk ? translated(QT_TRANSLATE_NOOP("DriveTexts", "External hard disk"))
                                             : translated(QT_TRANSLATE_NOOP("DriveTexts", "Stick or card"));
    }
    return name;
}

QString drive_name(const Drive& drive) {
    const QString size = QLocale().formattedDataSize(drive.size, 0, QLocale::DataSizeSIFormat);
    return QStringLiteral("%1 (%2)").arg(drive_word(drive), size);
}

QIcon drive_icon(const Drive& drive) {
    // The names a theme may hold, the nearest first.
    QStringList names;
    if (drive.kind == DriveKind::disk) {
        names = {QStringLiteral("drive-harddisk-usb"), QStringLiteral("drive-harddisk")};
    } else {
        if (drive.kind == DriveKind::card) {
            names.append(QStringLiteral("media-flash-sd-mmc"));
        }
        names += {QStringLiteral("drive-removable-media-usb"), QStringLiteral("drive-removable-media")};
    }
    for (const QString& name : std::as_const(names)) {
        if (const QIcon icon = QIcon::fromTheme(name); !icon.isNull()) {
            return icon;
        }
    }
    return QApplication::style()->standardIcon(QStyle::SP_DriveHDIcon);
}

QString locked_text(const Drive& drive) {
    switch (drive.reason) {
    case DriveReason::boot_image:
    case DriveReason::boot_partition:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It starts a computer or installs a system on one. Changing it "
                                                  "could break that, so Tidystick leaves it alone. Use another "
                                                  "stick or card."));
    case DriveReason::other_file_system:
        if (is_encrypted(drive)) {
            return translated(QT_TRANSLATE_NOOP("DriveTexts", "It is protected by a password, which players cannot open and "
                                                      "Tidystick does not change. Use another stick or card."));
        }
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was prepared in a way that many players do not read and "
                                                  "Tidystick cannot change. Use another stick or card."));
    case DriveReason::no_file_system:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It is empty or cannot be read. Take it out, plug it in again and "
                                                  "try once more, or use another one."));
    case DriveReason::write_protected:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It is locked. A card has a small slider on its side: take "
                                                          "the card out, push the slider to the other end and plug it "
                                                          "in again. A stick may have a lock switch."));
    case DriveReason::mounted_read_only:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It can only be looked at now, which often means it is damaged. "
                                                  "Take it out and plug it in again. If that does not help, copy "
                                                  "your files off it and use another one."));
    case DriveReason::active_partition:
    case DriveReason::none:
        break;
    }
    return translated(QT_TRANSLATE_NOOP("DriveTexts", "Tidystick cannot change it. Use another stick or card."));
}

QString reason_text(const Drive& drive) {
    if (drive.state == DriveState::locked) {
        return locked_text(drive);
    }
    return drive.state == DriveState::warned ? active_partition_text() : QString();
}

QString parts_text(const Drive& drive) {
    if (drive.other_parts == 0) {
        return {};
    }
    return translated(QT_TRANSLATE_NOOP("DriveTexts", "It is divided into several parts. Only this one is shown and "
                                                      "changed, the others stay as they are."));
}

QStringList warnings(const Drive& drive, const Arrangement& arrangement) {
    QStringList texts;
    if (arrangement.was_top_folder(QStringLiteral("DCIM"))) {
        texts.append(translated(QT_TRANSLATE_NOOP("DriveTexts", "This looks like a camera's card. If its files are moved, "
                                                        "renamed, deleted or put in another order, the camera may "
                                                        "no longer show your pictures.")));
    }
    if (arrangement.was_top_folder(QStringLiteral("Android"))) {
        texts.append(translated(QT_TRANSLATE_NOOP("DriveTexts", "This looks like a phone's card. If its files are moved, "
                                                        "renamed, deleted or put in another order, the phone's apps "
                                                        "may no longer find them.")));
    }
    if (drive.state == DriveState::warned) {
        texts.append(active_partition_text());
    }
    return texts;
}

QString name_problem_text(NameProblem problem) {
    switch (problem) {
    case NameProblem::none:
        return {};
    case NameProblem::empty:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "Type a name."));
    case NameProblem::character:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "A name cannot hold any of these: \" * / : < > ? \\ |"));
    case NameProblem::end:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "A name cannot end with a dot or a space."));
    case NameProblem::too_long:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "That name is too long."));
    case NameProblem::reserved:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "That name is kept for something else on a stick or card."));
    case NameProblem::taken:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "Something here is called that already. Names that differ only "
                                                          "in capital letters count as the same."));
    case NameProblem::boot_file:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "That name would make this stick or card one that starts a "
                                                          "computer."));
    }
    return {};
}

QString names_text(const QStringList& names) {
    const QString first = names.first(std::min(names.size(), names_in_a_text)).join(QStringLiteral(", "));
    const auto more = static_cast<int>(names.size() - names_in_a_text);
    return more <= 0 ? first
                     : QCoreApplication::translate("DriveTexts", "%1 and %n more", nullptr, more).arg(first);
}

QString plain_tool_tip(const QString& text) {
    return Qt::mightBeRichText(text) ? Qt::convertFromPlainText(text, Qt::WhiteSpacePre) : text;
}

QString mount_error_text(DriveError error) {
    switch (error) {
    case DriveError::gone:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "The stick or card is gone. Plug it in again."));
    case DriveError::locked:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "Tidystick cannot change it. Use another stick or card."));
    case DriveError::busy:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "Another program is using it right now. Wait a moment, then press "
                                                  "“Read again”."));
    case DriveError::other_user:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "Another user of this computer has it open. Let them eject it, or "
                                                  "take it out and plug it in again."));
    case DriveError::not_allowed:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "This computer did not allow opening it. Ask the person who looks "
                                                  "after the computer."));
    case DriveError::cancelled:
    case DriveError::no_service: // it may be open all the same, so not to be taken out
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not opened. Press “Read again” to try once more."));
    case DriveError::damaged:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It cannot be opened, as it may be damaged. Take it out, plug it in "
                                                  "again and try once more, or use another one."));
    case DriveError::no_driver:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "This computer cannot open a stick or card of this kind right now. "
                                                  "Most often that is so after an update of its system: restart the "
                                                  "computer and try again."));
    case DriveError::changed:
    case DriveError::untouched:
    case DriveError::bad_name:
    case DriveError::no_tool:
    case DriveError::system_use: // opening never asks the system for a part of the drive
    case DriveError::failed:
        break;
    }
    return translated(QT_TRANSLATE_NOOP("DriveTexts", "It could not be opened. Take it out, plug it in again and try once "
                                              "more."));
}

QString eject_error_text(DriveError error) {
    switch (error) {
    case DriveError::gone:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "The stick or card was taken out before it was ready. Plug it in "
                                                  "again and look whether everything is there."));
    case DriveError::busy:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "Another program still uses it, so do not unplug it yet. Close "
                                                  "windows that show its files, then press “Eject”."));
    case DriveError::system_use:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "The system itself uses a part of it, so do not unplug it yet. "
                                                  "Ask the person who looks after the computer."));
    case DriveError::other_user:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "Another user of this computer has it open, so do not unplug it "
                                                  "yet. Let them eject it."));
    case DriveError::not_allowed:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It could not be ejected, as this computer did not allow it, "
                                                  "so do not unplug it yet. Ask the person who looks after the "
                                                  "computer."));
    case DriveError::locked:
    case DriveError::changed:
    case DriveError::untouched:
    case DriveError::bad_name:
    case DriveError::no_tool:
    case DriveError::cancelled:
    case DriveError::damaged:
    case DriveError::no_driver:
    case DriveError::no_service:
    case DriveError::failed:
        break;
    }
    return translated(QT_TRANSLATE_NOOP("DriveTexts", "It could not be ejected, so do not unplug it yet. Wait a moment, then "
                                              "press “Eject” again."));
}

QString prepare_error_text(DriveError error) {
    switch (error) {
    case DriveError::gone:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "The stick or card was taken out before it was ready. Plug it in "
                                                  "again and prepare it once more."));
    case DriveError::locked:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not prepared, as it takes no changes. Nothing was erased."));
    case DriveError::changed:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not prepared, as it is not as it was when you were asked. "
                                                  "Nothing was erased. Look it over and try again."));
    case DriveError::no_tool:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not prepared, as a program for it is missing on this "
                                                  "computer. Nothing was erased. Ask the person who looks after the "
                                                  "computer to install “dosfstools” and “exfatprogs”."));
    case DriveError::busy:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not prepared, as another program still uses it. Nothing was "
                                                  "erased. Close windows that show its files and try again."));
    case DriveError::system_use:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not prepared, as the system uses a part of it. Nothing was "
                                                  "erased. Ask the person who looks after the computer."));
    case DriveError::other_user:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not prepared, as another user of this computer has it open. "
                                                  "Nothing was erased. Let them eject it."));
    case DriveError::not_allowed:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not prepared, as this computer did not allow it. Nothing was "
                                                  "erased. Ask the person who looks after the computer."));
    case DriveError::cancelled:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not prepared. Nothing was erased."));
    case DriveError::untouched:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It could not be prepared. Nothing was erased. Take it out, plug it in "
                                                  "again and try once more."));
    case DriveError::bad_name:
    case DriveError::damaged:
    case DriveError::no_driver:
    case DriveError::no_service:
    case DriveError::failed:
        break;
    }
    return translated(QT_TRANSLATE_NOOP("DriveTexts", "It could not be prepared, and what was on it may be lost. Take it out, plug "
                                              "it in again and try once more. If it happens again, use another one."));
}

QString rename_error_text(DriveError error) {
    switch (error) {
    case DriveError::gone:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "The stick or card was taken out while it was being renamed. Plug it "
                                                  "in again and look what it is called."));
    case DriveError::locked:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not renamed, as Tidystick cannot change this one."));
    case DriveError::changed:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not renamed, as it is not as it was when you were asked. "
                                                  "Look it over and try again."));
    case DriveError::bad_name:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not renamed, as it cannot hold this name."));
    case DriveError::busy:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not renamed, as another program still uses it. Close "
                                                  "windows that show its files and try again."));
    case DriveError::system_use:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not renamed, as the system uses a part of it."));
    case DriveError::other_user:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not renamed, as another user of this computer has it open. "
                                                  "Let them eject it."));
    case DriveError::not_allowed:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not renamed, as this computer did not allow it. Ask the "
                                                  "person who looks after the computer."));
    case DriveError::cancelled:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It was not renamed."));
    case DriveError::untouched:
        return translated(QT_TRANSLATE_NOOP("DriveTexts", "It could not be renamed. Take it out, plug it in again and try "
                                                  "once more."));
    case DriveError::no_tool:
    case DriveError::damaged:
    case DriveError::no_driver:
    case DriveError::no_service:
    case DriveError::failed:
        break;
    }
    return translated(QT_TRANSLATE_NOOP("DriveTexts", "It could not be renamed, and its name may be as it was. Its files are "
                                              "as they were. Take it out, plug it in again and try once more."));
}

} // namespace tidystick
