// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A fake of lstat, linked over the real one with --wrap (CMakeLists.txt), so that a test can answer as a damaged drive
// does. For one source file of a program.
#pragma once

#include "reading_gate.h"

#include <cerrno>
#include <filesystem>
#include <functional>
#include <optional>

#include <sys/stat.h>

// Set while a test answers: the error for the path, 0 for the real answer. The window reads on a thread of its own, so
// a test sets it before the reading starts and takes it back after.
inline std::function<int(const std::filesystem::path&)>& answer_to_lstat() {
    static std::function<int(const std::filesystem::path&)> answer;
    return answer;
}

// Set while a test answers: true for a path that lies on another drive, as a folder another drive is mounted on does.
inline std::function<bool(const std::filesystem::path&)>& other_device_to_lstat() {
    static std::function<bool(const std::filesystem::path&)> other;
    return other;
}

// Set while a test answers: the number of a file that a device without a clock wrote. Linux reads its empty date as the last
// day of November 1979, and no call can give a file that date on FAT or exFAT.
inline std::optional<ino_t>& undated_to_lstat() {
    static std::optional<ino_t> file;
    return file;
}

// Holds each lstat, as a failing drive does.
using LstatGate = ReadingGate<struct ReadingOfLstat>;

// NOLINTNEXTLINE(bugprone-reserved-identifier): the name --wrap links over
extern "C" int __real_lstat(const char* path, struct stat* status);

// NOLINTNEXTLINE(bugprone-reserved-identifier,misc-definitions-in-headers): the name --wrap links over, one file includes it
extern "C" int __wrap_lstat(const char* path, struct stat* status) {
    LstatGate::pass();
    if (const int error = answer_to_lstat() ? answer_to_lstat()(path) : 0; error != 0) {
        errno = error;
        return -1;
    }
    const int answer = __real_lstat(path, status);
    if (answer == 0 && other_device_to_lstat() && other_device_to_lstat()(path)) {
        ++status->st_dev;
    }
    constexpr time_t empty_date = 312768000;
    if (answer == 0 && undated_to_lstat() == status->st_ino) {
        status->st_mtim.tv_sec = empty_date;
    }
    return answer;
}
