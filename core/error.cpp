// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "error.h"

#include <QCoreApplication>
#include <QDebug>
#include <QFile>
#include <QLoggingCategory>

#include <system_error>

namespace tidystick {
namespace {

// The standard library's text of a failure that has a sentence of its own: for whoever looks for it, with
// QT_LOGGING_RULES="tidystick.technical.debug=true".
Q_LOGGING_CATEGORY(technical, "tidystick.technical", QtWarningMsg)

ErrorKind kind_of(const std::error_code& code) {
    if (code == std::errc::no_space_on_device) {
        return ErrorKind::no_space_to_order;
    }
    if (code == std::errc::read_only_file_system) {
        return ErrorKind::locked;
    }
    if (code == std::errc::no_such_device || code == std::errc::no_such_device_or_address) {
        return ErrorKind::drive_gone;
    }
    if (code == std::errc::io_error) {
        return ErrorKind::drive_failed;
    }
    if (code == std::errc::file_exists || code == std::errc::no_such_file_or_directory) {
        return ErrorKind::changed;
    }
    if (code == std::errc::file_too_large) {
        return ErrorKind::file_too_large;
    }
    if (code == std::errc::permission_denied || code == std::errc::operation_not_permitted) {
        return ErrorKind::not_permitted;
    }
    return ErrorKind::stopped;
}

} // namespace

// One function, so that each sentence stands once; lupdate reads them from here.
QString message(const Error& error) {
    const auto text = [](const char* source) { return QCoreApplication::translate("tidystick", source); };
    const QString name = QFile::decodeName(error.name.c_str());
    switch (error.kind) {
    case ErrorKind::unreadable:
        return text(QT_TRANSLATE_NOOP("tidystick", "This stick or card cannot be read. Take it out, plug it in again "
                                                   "and try once more."));
    case ErrorKind::unsupported:
        return text(QT_TRANSLATE_NOOP(
            "tidystick", "This folder is not on a USB stick or SD card that Tidystick can sort. Choose another one."));
    case ErrorKind::starts_computer:
        return text(QT_TRANSLATE_NOOP("tidystick", "The file %1 shows that this stick or card starts a computer or "
                                                   "installs a system on one. Changing it could break that, so "
                                                   "Tidystick leaves it alone. Use another stick or card."))
            .arg(name);
    case ErrorKind::boot_file:
        return text(QT_TRANSLATE_NOOP("tidystick", "The file %1 would make this stick or card one that starts a "
                                                   "computer, and Tidystick changes none of those. Take it out of the "
                                                   "list, or move it to another folder, and try again."))
            .arg(name);
    case ErrorKind::boot_file_on_the_way:
        return text(QT_TRANSLATE_NOOP("tidystick", "%1 and a folder cannot be moved at once, as that would make this stick "
                                                   "or card one that starts a computer for a moment. Take back one of "
                                                   "the two moves, write, then do the other."))
            .arg(name);
    case ErrorKind::locked:
        return text(QT_TRANSLATE_NOOP("tidystick", "This stick or card cannot be changed. If it has a lock switch, "
                                                   "unlock it and try again."));
    case ErrorKind::too_many_files:
        return text(QT_TRANSLATE_NOOP("tidystick", "There are too many files in the top folder to change their "
                                                   "order. Move some into a folder and try again."));
    case ErrorKind::no_space_to_order:
        return text(QT_TRANSLATE_NOOP("tidystick", "There is too little free space on the stick or card to change the "
                                                   "order. Free some and try again."));
    case ErrorKind::no_space_for_files:
        return text(QT_TRANSLATE_NOOP("tidystick", "The new files do not fit on the stick or card. Take some of them "
                                                   "out of the list, or free some space, and try again."));
    case ErrorKind::file_too_large:
        return text(QT_TRANSLATE_NOOP("tidystick", "%1 is too large: this stick or card holds files up to 4 GB each. "
                                                   "Take it out of the list and try again."))
            .arg(name);
    case ErrorKind::name_taken:
        return text(QT_TRANSLATE_NOOP("tidystick", "%1 could not be put back, as its name is taken. Rename it and try "
                                                   "again."))
            .arg(name);
    case ErrorKind::name_needed:
        return text(QT_TRANSLATE_NOOP("tidystick", "Tidystick needs the name %1 for itself while it copies. Rename "
                                                   "the file or folder called that and try again."))
            .arg(name);
    case ErrorKind::work_folder_name:
        return text(QT_TRANSLATE_NOOP("tidystick", "The file %1 has a name that Tidystick needs for itself while it sets "
                                                   "the order. Rename or remove that file in another program and try "
                                                   "again."))
            .arg(name);
    case ErrorKind::same_names:
        return text(QT_TRANSLATE_NOOP("tidystick", "Two files in one folder are called %1. Move one of them to "
                                                   "another folder and try again."))
            .arg(name);
    case ErrorKind::order_not_set:
        if (name.isEmpty()) {
            return text(QT_TRANSLATE_NOOP("tidystick", "The order could not be set in the top folder. Another program "
                                                       "may have changed it. Try again."));
        }
        return text(QT_TRANSLATE_NOOP("tidystick", "The order could not be set in %1. Another program may have "
                                                   "changed the folder. Try again."))
            .arg(name);
    case ErrorKind::other_run:
        return text(QT_TRANSLATE_NOOP("tidystick", "Another sort is running on this stick or card. Wait until it ends "
                                                   "and try again."));
    case ErrorKind::changed:
        return text(QT_TRANSLATE_NOOP("tidystick", "Another program changed what is on the stick or card. Look at the "
                                                   "list again and try once more."));
    case ErrorKind::damaged_name:
        return text(QT_TRANSLATE_NOOP("tidystick", "The name %1 on this stick or card is damaged, so the list of files "
                                                   "cannot be read. Copy your files off it, then choose “Prepare for "
                                                   "player” to erase it and start again."))
            .arg(name);
    case ErrorKind::damaged_folder:
        return text(QT_TRANSLATE_NOOP("tidystick", "The folder %1 on this stick or card is damaged: it leads back to a "
                                                   "folder above it, so the list of files cannot be read. Copy your "
                                                   "files off it, then choose “Prepare for player” to erase it and "
                                                   "start again."))
            .arg(name);
    case ErrorKind::drive_inside:
        return text(QT_TRANSLATE_NOOP("tidystick", "Another drive is open in %1, so it cannot be deleted now. Eject that "
                                                   "drive, look at the list again and mark once more what is to be "
                                                   "deleted."))
            .arg(name);
    case ErrorKind::drive_inside_stays:
        return text(QT_TRANSLATE_NOOP("tidystick", "Another drive is open in %1, so neither it nor anything beside it in "
                                                   "its folder can be added, moved, renamed or put in another order "
                                                   "now. Eject that drive and try again, or leave that folder as it "
                                                   "is."))
            .arg(name);
    case ErrorKind::source_unreadable:
        return text(QT_TRANSLATE_NOOP("tidystick", "%1 could not be read. Check that it is still there, or take it "
                                                   "out of the list, and try again."))
            .arg(name);
    case ErrorKind::drive_gone:
        return text(QT_TRANSLATE_NOOP("tidystick", "The stick or card is gone. Plug it in again; the next write "
                                                   "finishes what was started."));
    case ErrorKind::drive_failed:
        return text(QT_TRANSLATE_NOOP("tidystick", "The stick or card reported a fault. Take it out, plug it in again "
                                                   "and try once more. If it happens again, copy your files off it "
                                                   "and use another one."));
    case ErrorKind::made_read_only:
        return text(QT_TRANSLATE_NOOP("tidystick", "The stick or card was made read-only after an error on it. Copy "
                                                   "your files off it, then choose “Prepare for player” to erase it "
                                                   "and start again."));
    case ErrorKind::not_permitted:
        return text(QT_TRANSLATE_NOOP("tidystick", "Tidystick is not allowed to change this stick or card now. Take it "
                                                   "out, plug it in again and try once more."));
    case ErrorKind::computer_full:
        return text(QT_TRANSLATE_NOOP("tidystick", "There is too little free space on this computer, where converted "
                                                   "files wait until they are copied. Nothing on the stick or card was "
                                                   "changed. Free some space on the computer, or convert fewer files at "
                                                   "once, and try again."));
    case ErrorKind::computer_folder:
        return text(QT_TRANSLATE_NOOP("tidystick", "Converted files wait in the folder %1 on this computer, and "
                                                   "Tidystick cannot write there. Nothing on the stick or card was "
                                                   "changed. Check that you may change that folder and try again."))
            .arg(name);
    case ErrorKind::cancelled:
        return text(QT_TRANSLATE_NOOP("tidystick", "Stopped. Try again to go on."));
    case ErrorKind::stopped:
        break;
    }
    return text(QT_TRANSLATE_NOOP("tidystick", "The work stopped before its end. Try again: it finishes what was "
                                               "started. If it stops once more, take the stick or card out, plug it "
                                               "in and try again."));
}

void stop_if_asked(const std::stop_token& stop) {
    if (stop.stop_requested()) {
        throw Refusal({ErrorKind::cancelled});
    }
}

Error error_of_current_exception() {
    try {
        throw;
    } catch (const Refusal& refusal) {
        return refusal.error();
    } catch (const std::system_error& error) {
        // A failure with a sentence of its own is told by that sentence alone; one whose sentence asks for a name that
        // is not known here, or has none, is not.
        ErrorKind kind = kind_of(error.code());
        if (kind == ErrorKind::file_too_large) {
            // The sentence of a file that is too large asks for the file's name, which is not known here; without a
            // name it would start with a blank, so the failure counts as an unforeseen one.
            kind = ErrorKind::stopped;
        }
        if (kind == ErrorKind::stopped) {
            qWarning() << error.what();
        } else {
            qCDebug(technical) << error.what();
        }
        return {kind};
    } catch (const std::exception& error) {
        qWarning() << error.what();
        return {ErrorKind::stopped};
    }
}

} // namespace tidystick
