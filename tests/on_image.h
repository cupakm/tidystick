// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// For the tests that write_on_images.py runs on a mounted image, the drive's top folder as their first argument.
#pragma once

#include "drive_contents.h"

#include <QString>
#include <QtGlobal>

#include <filesystem>
#include <fstream>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

namespace on_image {

// Refuses to clear anything but a test image: its name is the label images.py gives.
inline void clear(const std::filesystem::path& root) {
    if (!root.filename().string().starts_with("TIDYTEST")) {
        qFatal("not a test image");
    }
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
        std::filesystem::remove_all(entry);
    }
}

// Without opening it: closing a written file takes 0.1 s on a FAT drive mounted with flush.
inline void make_file(const std::filesystem::path& path, std::uintmax_t size) {
    constexpr mode_t file_permissions = 0644;
    if (mknod(path.c_str(), S_IFREG | file_permissions, 0) != 0 ||
        truncate(path.c_str(), static_cast<off_t>(size)) != 0) {
        qFatal("no file");
    }
}

inline std::string read_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

// "a d(x y)": the entries in the order the drive holds them.
// NOLINTNEXTLINE(misc-no-recursion): a folder's listing holds its children's listings
inline QString listed(const tidystick::DriveContents& contents, int folder = tidystick::top_entry) {
    QStringList names;
    for (const int child : contents.entries[static_cast<std::size_t>(folder)].children) {
        const tidystick::DriveEntry& entry = contents.entries[static_cast<std::size_t>(child)];
        names.append(QString::fromStdString(entry.name) +
                     (entry.folder ? QStringLiteral("(%1)").arg(listed(contents, child)) : QString()));
    }
    return names.join(u' ');
}

inline QString listed(const std::filesystem::path& root) {
    return listed(tidystick::read_contents(root));
}

} // namespace on_image
