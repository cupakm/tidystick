// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "drive_lock.h"

#include "boot_files.h"
#include "error.h"
#include "set_order.h"

#include <cerrno>
#include <system_error>

#include <sys/file.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace tidystick {

namespace fs = std::filesystem;

fs::path checked_folder(const fs::path& folder) {
    std::error_code error;
    const fs::path real = fs::canonical(folder, error);
    struct statfs system{};
    if (error || statfs(real.c_str(), &system) != 0) {
        throw Refusal({ErrorKind::unreadable});
    }
    if (!is_fat(real) && !is_exfat(real)) {
        throw Refusal({ErrorKind::unsupported});
    }
    if (const auto boot_file = find_boot_file(drive_root(real))) {
        throw Refusal({ErrorKind::starts_computer, boot_file->string()});
    }
    return real;
}

DriveLock::DriveLock(const fs::path& root)
    : m_root(root), m_folder(opendir(root.c_str()), [](DIR* opened) { return closedir(opened); }) {
    if (!m_folder) {
        throw fs::filesystem_error("open", root, std::error_code(errno, std::generic_category()));
    }
    if (flock(dirfd(m_folder.get()), LOCK_EX | LOCK_NB) != 0) {
        throw Refusal({ErrorKind::other_run});
    }
}

void DriveLock::flush() const {
    if (syncfs(dirfd(m_folder.get())) != 0) {
        throw fs::filesystem_error("sync", m_root, std::error_code(errno, std::generic_category()));
    }
}

void DriveLock::try_flush() const noexcept {
    syncfs(dirfd(m_folder.get()));
}

} // namespace tidystick
