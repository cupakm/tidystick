// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "pull_safe.h"

#include "set_order.h"

#include <cerrno>
#include <exception>
#include <system_error>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tidystick {
namespace {

namespace fs = std::filesystem;

constexpr mode_t new_folder_mode = 0755;
// A process may have some thousand files open.
constexpr std::size_t most_held = 256;

// The folder alone: which entries it holds.
void fsync_folder(const fs::path& path) {
    const OpenFile file(path, O_RDONLY | O_DIRECTORY); // NOLINT(hicpp-signed-bitwise): the flags of open
    if (!file.is_open() || fsync(file.get()) != 0) {
        throw last_error("write back");
    }
}

} // namespace

void flush_drive(const fs::path& folder) {
    const OpenFile file(folder, O_RDONLY | O_DIRECTORY); // NOLINT(hicpp-signed-bitwise): the flags of open
    if (!file.is_open() || syncfs(file.get()) != 0) {
        throw fs::filesystem_error("sync", folder, std::error_code(errno, std::generic_category()));
    }
}

bool make_folder(const fs::path& path) {
    // On FAT the folder's empty cluster has to go before its name. A sync of the parent writes both in the order they
    // changed, and so only when nothing of the parent waits from before. Left to the system the name can go alone: a pull
    // then leaves a folder full of what was on the cluster, which turns the drive read-only when it is read.
    const bool fat = is_fat(path.parent_path());
    if (fat) {
        fsync_folder(path.parent_path());
    }
    if (mkdir(path.c_str(), new_folder_mode) != 0) {
        if (errno == EEXIST) {
            return false;
        }
        throw last_error("create folder");
    }
    // Of a folder just made this writes the list of the clusters, on FAT without its name, which is its parent's to write.
    fsync_folder(path);
    if (fat) {
        fsync_folder(path.parent_path());
    }
    return true;
}

Removals::~Removals() {
    try {
        write_back();
    } catch (const std::exception&) { // NOLINT(bugprone-empty-catch): the error that ends the work is the one to tell
    }
}

void Removals::remove(const fs::path& path, bool folder) {
    // NOLINTNEXTLINE(hicpp-signed-bitwise): the flags of open
    OpenFile held(path, O_PATH | O_NOFOLLOW);
    if (!held.is_open()) {
        throw last_error("open");
    }
    if ((folder ? rmdir(path.c_str()) : unlink(path.c_str())) != 0) {
        throw last_error("delete");
    }
    m_held.push_back(std::move(held));
    // What was removed in a folder that is gone went with it.
    m_folders.erase(path);
    m_folders.insert(path.parent_path());
    if (m_held.size() >= most_held) {
        write_back();
    }
}

void Removals::write_back() {
    for (const fs::path& folder : m_folders) {
        fsync_folder(folder);
    }
    m_folders.clear();
    m_held.clear();
}

} // namespace tidystick
