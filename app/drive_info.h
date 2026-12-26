// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the details window tells of a drive, as plain data: what was read and the texts for it. Technical words are
// fine here, and only here.
#pragma once

#include "drive.h"
#include "drive_report.h"

#include <QList>
#include <QString>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>

namespace tidystick {

// What reading the open drive found; the drive is not changed.
struct ContentsFacts {
    ContentsReport report;
    // An interrupted run left something for the next one to finish.
    bool unfinished = false;
    // A file on it tells that it starts a computer, its path from the top folder.
    std::optional<std::filesystem::path> boot_file;
    // The search for such a file could not go through every folder.
    bool boot_file_unknown = false;
};

// Nothing when the top folder cannot be read, or the reading was stopped, or it failed; a folder this user may not list
// is skipped and counted. Changes nothing: it opens no file for writing, and mounts nothing.
[[nodiscard]] std::optional<ContentsFacts> read_facts(const std::filesystem::path& root, const std::stop_token& stop);

// The file system's cluster size in bytes. Asked only once the drive's free space is known: before that the system
// counts the free clusters, which takes seconds on a large drive.
[[nodiscard]] std::optional<std::uintmax_t> read_cluster_bytes(const std::filesystem::path& root);

enum class ContentsState {
    not_open, // the drive is not mounted: nothing of its contents is read
    reading,
    unreadable,
    read,
};

struct InfoSubject {
    Drive drive;
    // What the drives library read with the list; none for a drive it no longer lists.
    std::optional<DriveDetails> details;
    ContentsState state = ContentsState::not_open;
    // When `state` is `read`.
    ContentsFacts facts;
    // Of the file system; `cluster_failed` once it was asked and could not be told.
    std::optional<std::uintmax_t> cluster_bytes;
    bool cluster_failed = false;
};

struct InfoRow {
    QString label;
    QString value;
    // Shown in the window, left out when the text is copied.
    bool private_data = false;
};

struct InfoSection {
    QString title;
    QList<InfoRow> rows;
};

[[nodiscard]] QList<InfoSection> info_sections(const InfoSubject& subject);
// The text to copy: without the private rows.
[[nodiscard]] QString info_text(const QList<InfoSection>& sections);
// `padding`: pixels around each cell, as the window's font asks for.
[[nodiscard]] QString info_html(const QList<InfoSection>& sections, int padding);

} // namespace tidystick
