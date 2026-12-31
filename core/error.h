// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>

#include <stdexcept>
#include <stop_token>
#include <string>
#include <utility>

namespace tidystick {

enum class ErrorKind {
    unreadable,       // the folder or drive cannot be read
    unsupported,      // neither FAT nor exFAT
    starts_computer,  // it has a boot file, the one named
    boot_file,        // the plan makes the file one that starts a computer
    boot_file_on_the_way, // the same until everything has moved
    locked,           // read-only
    too_many_files,   // a FAT16 top folder cannot grow
    no_space_to_order,
    no_space_for_files,
    file_too_large,   // FAT holds no file of 4 GiB or more
    name_taken,       // an interrupted run's entry cannot come back
    name_needed,      // a file or folder of the user has the name of the copy folder
    work_folder_name, // a file, not a folder, has the name of a work folder
    same_names,       // two entries of one folder with one name
    order_not_set,    // the folder whose order it is, by its path from the drive's top; empty for the top folder
    other_run,        // another run holds the drive
    changed,          // the drive is not as it was read
    damaged_name,     // the drive lists the entry named, and finds none of that name
    damaged_folder,   // the folder named holds one that it is in itself
    drive_inside,     // the entry named, to be deleted, has another drive mounted on it
    drive_inside_stays, // the same for one to move, to be renamed, or in a folder whose order is set
    source_unreadable,
    drive_gone,
    drive_failed,     // the hardware reports an error
    made_read_only,   // the drive was remounted read-only after an error on it, not locked by a switch
    not_permitted,    // EACCES or EPERM: the stick is open by another user, or a file on it is not ours
    computer_full,    // the disk of this computer that the converted songs wait on has too little room
    computer_folder,  // the folder of this computer named, where they wait, cannot be made or written
    cancelled,
    stopped,          // anything else; stays last, error_test checks every kind up to it
};

// What went wrong, and the file or folder it is about, if any.
struct Error {
    ErrorKind kind = ErrorKind::stopped;
    std::string name;

    bool operator==(const Error&) const = default;
};

// The sentence for the user, in the language of the installed translators: what happened and what to do next.
[[nodiscard]] QString message(const Error& error);

// Carries an Error out of the core's functions; never leaves the core.
class Refusal : public std::runtime_error {
public:
    explicit Refusal(Error error) : std::runtime_error("Refusal"), m_error(std::move(error)) {}
    [[nodiscard]] const Error& error() const { return m_error; }

private:
    Error m_error;
};

// Refuses as `cancelled` once the user has asked for a stop.
void stop_if_asked(const std::stop_token& stop);

// The Error of the exception being handled; the technical text of an unforeseen one goes to the log.
[[nodiscard]] Error error_of_current_exception();

} // namespace tidystick
