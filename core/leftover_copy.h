// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "drive_contents.h"

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <vector>

namespace tidystick {

// TIDYSTK.TMP in the top folder, as an interrupted run of 1.2.4 or before left it. A pull could leave it on the clusters of
// the song that it became; when that song was then deleted, on those of whatever came there since. Removing it frees them,
// and the next copy is written over what still holds them. Which files hold them no system call tells: their bytes do.
class LeftoverCopy {
public:
    explicit LeftoverCopy(const std::filesystem::path& root);

    [[nodiscard]] std::uintmax_t size() const { return m_size; }

    struct Sharers {
        // By their places in the DriveContents.
        std::vector<int> files;
        // Those of them that could not be read, and so cannot be copied.
        std::vector<int> unreadable;
        // A folder lies on them, or they cannot be read: it has to stay.
        bool stays = false;
    };
    // Compares the first bytes of its clusters with those of the files' clusters: of all in a file that came after it by
    // its dates or has its size, of some in the others. `entries` are the files to look at.
    [[nodiscard]] Sharers sharers(const DriveContents& contents, const std::vector<int>& entries, const std::stop_token& stop);

    // Whether anything was written to its clusters since sharers() or the last call; also when that cannot be
    // told.
    [[nodiscard]] bool is_written_over();

    void remove() const;

private:
    template <typename Use>
    void each_head(Use use) const;
    [[nodiscard]] bool has_newer_empty_folder(const DriveContents& contents) const;

    std::filesystem::path m_root;
    std::filesystem::path m_path;
    std::uintmax_t m_size = 0;
    // Seconds since 1970, less what FAT rounds off; what was made since the second one may have come after it.
    std::int64_t m_made = 0;
    std::int64_t m_newer_from = 0;
    std::uintmax_t m_cluster = 0;
    bool m_is_fat = false;
    // Of the first bytes of each cluster that is read.
    std::vector<std::uint64_t> m_hashes;
};

} // namespace tidystick
