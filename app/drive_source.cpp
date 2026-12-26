// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#include "drive_source.h"

namespace tidystick {

SystemDrives::SystemDrives(DriveSources sources, QObject* parent)
    : DriveSource(parent), m_drives(std::move(sources)) {
    connect(&m_drives, &Drives::changed, this, &DriveSource::changed);
    connect(&m_drives, &Drives::mounted, this, &DriveSource::mounted);
    connect(&m_drives, &Drives::mount_failed, this, &DriveSource::mount_failed);
    connect(&m_drives, &Drives::ejected, this, &DriveSource::ejected);
    connect(&m_drives, &Drives::eject_failed, this, &DriveSource::eject_failed);
    connect(&m_drives, &Drives::prepared, this, &DriveSource::prepared);
    connect(&m_drives, &Drives::prepare_failed, this, &DriveSource::prepare_failed);
    connect(&m_drives, &Drives::renamed, this, &DriveSource::renamed);
    connect(&m_drives, &Drives::rename_failed, this, &DriveSource::rename_failed);
}

} // namespace tidystick
