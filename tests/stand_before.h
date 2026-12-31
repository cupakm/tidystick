// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "drive.h"

#include <algorithm>

namespace tidystick {

// A source that stands before another one and shows one drive of its alone: what it lists, tells and signals is the
// other's. What it lets be done to a drive is for the source built on it to say.
class OneDriveSource : public DriveSource {
public:
    [[nodiscard]] QList<Drive> list() const override {
        QList<Drive> list = m_behind->list();
        list.removeIf([this](const Drive& drive) { return !is_the_one(drive); });
        return list;
    }

    [[nodiscard]] DriveService service() const override { return m_behind->service(); }
    [[nodiscard]] std::optional<DriveDetails> details(const QString& id) const override { return m_behind->details(id); }
    void refresh() override { m_behind->refresh(); }

protected:
    // Once, in the constructor of the source built on this one.
    void stand_before(DriveSource& behind) {
        m_behind = &behind;
        connect(&behind, &DriveSource::changed, this, &DriveSource::changed);
        connect(&behind, &DriveSource::mounted, this, &DriveSource::mounted);
        connect(&behind, &DriveSource::mount_failed, this, &DriveSource::mount_failed);
        connect(&behind, &DriveSource::ejected, this, &DriveSource::ejected);
        connect(&behind, &DriveSource::eject_failed, this, &DriveSource::eject_failed);
        connect(&behind, &DriveSource::prepared, this, &DriveSource::prepared);
        connect(&behind, &DriveSource::prepare_failed, this, &DriveSource::prepare_failed);
        connect(&behind, &DriveSource::renamed, this, &DriveSource::renamed);
        connect(&behind, &DriveSource::rename_failed, this, &DriveSource::rename_failed);
    }

    [[nodiscard]] virtual bool is_the_one(const Drive& drive) const = 0;
    [[nodiscard]] bool is_listed(const QString& id) const { return std::ranges::contains(list(), id, &Drive::id); }

private:
    DriveSource* m_behind = nullptr;
};

} // namespace tidystick
