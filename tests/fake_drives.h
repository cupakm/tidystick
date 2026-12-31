// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "drive.h"

#include <QHash>
#include <QSignalBlocker>
#include <QTimer>

#include <algorithm>
#include <array>
#include <functional>
#include <optional>
#include <stdexcept>

inline tidystick::FreeSpace free_of(qint64 bytes) {
    constexpr qint64 cluster_bytes = 4096;
    return {.bytes = bytes, .cluster_bytes = cluster_bytes};
}

// Drives that are folders; nothing is mounted or ejected.
class FakeDrives : public tidystick::DriveSource {
    Q_OBJECT

public:
    [[nodiscard]] QList<tidystick::Drive> list() const override { return drives; }
    [[nodiscard]] tidystick::DriveService service() const override { return service_state; }
    [[nodiscard]] std::optional<tidystick::DriveDetails> details(const QString& id) const override {
        const auto found = details_of.find(id);
        return found == details_of.end() ? std::nullopt : std::optional(*found);
    }
    void refresh() override {
        if (on_refresh) {
            on_refresh();
        }
    }

    void mount(const QString& id) override {
        mounts.append(id);
        if (!answers_mounts) {
            return;
        }
        answer_mount(id);
    }

    void answer_mount(const QString& id) {
        QTimer::singleShot(0, this, [this, id] {
            if (!std::ranges::contains(drives, id, &tidystick::Drive::id)) {
                emit mount_failed(id, tidystick::DriveError::gone);
                return;
            }
            if (find(id).state == tidystick::DriveState::locked) {
                emit mount_failed(id, tidystick::DriveError::locked);
                return;
            }
            if (mount_error) {
                if (*mount_error == tidystick::DriveError::gone) {
                    pull_out(id);
                }
                emit mount_failed(id, *mount_error);
                return;
            }
            tidystick::Drive& drive = find(id);
            drive.mount_point = folder_of(id);
            drive.old_mount = false;
            emit changed();
            emit mounted(id, drive.mount_point);
        });
    }

    void eject(const QString& id) override {
        ejects.append(id);
        QTimer::singleShot(0, this, [this, id] {
            if (!std::ranges::contains(drives, id, &tidystick::Drive::id)) {
                emit eject_failed(id, tidystick::DriveError::gone);
                return;
            }
            if (eject_error) {
                if (*eject_error == tidystick::DriveError::gone) {
                    pull_out(id);
                }
                emit eject_failed(id, *eject_error);
                return;
            }
            if (eject_removes) {
                drives.removeIf([&id](const tidystick::Drive& drive) { return drive.id == id; });
            } else {
                find(id).mount_point.clear();
            }
            emit changed();
            emit ejected(id);
        });
    }

    // Nothing is erased; the drive is made into one fresh file system in one partition, as a prepare does.
    void prepare(const tidystick::Drive& seen, const tidystick::Preparation& preparation) override {
        prepares.append(seen.id);
        last_prepared = seen;
        last_preparation = preparation;
        if (!answers_prepares) {
            return;
        }
        QTimer::singleShot(0, this, [this, seen, preparation] {
            const QString& id = seen.id;
            if (!std::ranges::contains(drives, id, &tidystick::Drive::id)) {
                emit prepare_failed(id, tidystick::DriveError::gone);
                return;
            }
            if (const auto refusal = objection(seen, find(id))) {
                emit prepare_failed(id, *refusal);
                return;
            }
            if (prepare_error) {
                if (*prepare_error == tidystick::DriveError::gone) {
                    pull_out(id);
                }
                emit prepare_failed(id, *prepare_error);
                return;
            }
            tidystick::Drive& drive = find(id);
            drive.label = preparation.label;
            drive.mount_point.clear();
            drive.file_system = preparation.file_system == tidystick::FileSystemKind::exfat ? QStringLiteral("exfat")
                                                                                           : QStringLiteral("vfat");
            drive.partitions = 1;
            drive.other_parts = 0;
            drive.others.clear();
            drive.free_space = free_of(drive.size);
            drive.state = tidystick::DriveState::usable;
            drive.reason = tidystick::DriveReason::none;
            drive.marked_active = false;
            emit changed();
            emit prepared(id);
        });
    }

    // Nothing is changed on the drive's folder; the name is.
    void rename(const tidystick::Drive& seen, const QString& label) override {
        renames.append(seen.id + u'=' + label);
        last_renamed = seen;
        if (!answers_renames) {
            return;
        }
        QTimer::singleShot(0, this, [this, seen, label] {
            const QString& id = seen.id;
            if (!std::ranges::contains(drives, id, &tidystick::Drive::id)) {
                emit rename_failed(id, tidystick::DriveError::gone);
                return;
            }
            auto refusal = objection(seen, find(id));
            const auto usable = tidystick::DriveState::usable;
            if (!refusal && (seen.state != usable || find(id).state != usable ||
                             !tidystick::nameable_file_system(find(id).file_system))) {
                refusal = tidystick::DriveError::locked;
            }
            if (refusal) {
                emit rename_failed(id, *refusal);
                return;
            }
            if (rename_error) {
                if (*rename_error == tidystick::DriveError::gone) {
                    pull_out(id);
                }
                emit rename_failed(id, *rename_error);
                return;
            }
            tidystick::Drive& drive = find(id);
            drive.label = label;
            drive.mount_point.clear();
            emit changed();
            emit renamed(id);
        });
    }

    // An external hard disk; its id is the folder.
    void plug_in_disk(const QString& folder, const QString& label) {
        QSignalBlocker blocker(this);
        plug_in(folder, label);
        drives.last().kind = tidystick::DriveKind::disk;
        blocker.unblock();
        emit changed();
    }

    // Its id is the folder.
    void plug_in(const QString& folder, const QString& label, tidystick::DriveReason reason = tidystick::DriveReason::none,
                 tidystick::DriveState state = tidystick::DriveState::usable) {
        tidystick::Drive drive;
        drive.id = folder;
        drive.label = label;
        drive.maker = QStringLiteral("Verbatim");
        drive.model = QStringLiteral("STORE N GO");
        constexpr qint64 gigabyte = 1'000'000'000;
        constexpr qint64 stick_size = 32 * gigabyte;
        drive.size = stick_size;
        drive.part_size = drive.size;
        drive.free_space = free_of(12 * gigabyte);
        drive.file_system = QStringLiteral("vfat");
        drive.state = state;
        drive.reason = reason;
        drive.write_protected = reason == tidystick::DriveReason::write_protected;
        drive.marked_active = reason == tidystick::DriveReason::active_partition;
        drives.append(drive);
        emit changed();
    }

    void pull_out(const QString& id) {
        drives.removeIf([&id](const tidystick::Drive& drive) { return drive.id == id; });
        emit changed();
    }

    void announce() { emit changed(); }

    QList<tidystick::Drive> drives;
    QHash<QString, tidystick::DriveDetails> details_of;
    tidystick::DriveService service_state = tidystick::DriveService::ready;
    std::optional<tidystick::DriveError> mount_error;
    std::optional<tidystick::DriveError> eject_error;
    std::optional<tidystick::DriveError> prepare_error;
    std::optional<tidystick::DriveError> rename_error;
    bool eject_removes = true;
    bool answers_mounts = true;
    bool answers_prepares = true;
    bool answers_renames = true;
    QStringList mounts;
    QStringList ejects;
    QStringList prepares;
    // "id=name", in the order asked, and the drive as it was shown the last time.
    QStringList renames;
    // The drive as it was shown the last time it was renamed or prepared.
    tidystick::Drive last_renamed;
    tidystick::Drive last_prepared;
    tidystick::Preparation last_preparation;
    // Called on refresh(), where the window re-reads the list after a write.
    std::function<void()> on_refresh;

private:
    // Why the library would not erase or rename this drive (drives/drives.cpp, objection).
    static std::optional<tidystick::DriveError> objection(const tidystick::Drive& seen, const tidystick::Drive& drive) {
        if (drive.write_protected) {
            return tidystick::DriveError::locked;
        }
        tidystick::Drive as_seen = drive;
        as_seen.mount_point = seen.mount_point;
        as_seen.old_mount = seen.old_mount;
        as_seen.free_space = seen.free_space;
        // What mounting hides or shows of one another; the mark itself is compared by marked_active.
        constexpr std::array by_mounting{tidystick::DriveReason::none, tidystick::DriveReason::mounted_read_only,
                                         tidystick::DriveReason::active_partition};
        if (std::ranges::contains(by_mounting, seen.reason) && std::ranges::contains(by_mounting, drive.reason)) {
            as_seen.state = seen.state;
            as_seen.reason = seen.reason;
        }
        return as_seen == seen ? std::nullopt : std::optional(tidystick::DriveError::changed);
    }

    static QString folder_of(const QString& id) { return id; }

    tidystick::Drive& find(const QString& id) {
        const auto found = std::ranges::find(drives, id, &tidystick::Drive::id);
        if (found == drives.end()) {
            Q_ASSERT_X(false, "FakeDrives::find", "no such drive");
            throw std::out_of_range("no such drive in the fake");
        }
        return *found;
    }
};
