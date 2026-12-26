// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "drive.h"

#include <QList>
#include <QObject>
#include <QString>

#include <optional>

namespace tidystick {

// The drives as the window sees them: Drives, or a stand-in in tests. What each function does is said at Drives.
class DriveSource : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    [[nodiscard]] virtual QList<Drive> list() const = 0;
    [[nodiscard]] virtual DriveService service() const = 0;
    // What was read of the drive besides its list entry; a source that has none says so.
    [[nodiscard]] virtual std::optional<DriveDetails> details(const QString& id) const {
        Q_UNUSED(id)
        return std::nullopt;
    }
    virtual void refresh() = 0;
    virtual void mount(const QString& id) = 0;
    virtual void eject(const QString& id) = 0;
    virtual void prepare(const Drive& seen, const Preparation& preparation) = 0;
    virtual void rename(const Drive& seen, const QString& label) = 0;

signals:
    void changed();
    void mounted(const QString& id, const QString& mount_point);
    void mount_failed(const QString& id, tidystick::DriveError error);
    void ejected(const QString& id);
    void eject_failed(const QString& id, tidystick::DriveError error);
    void prepared(const QString& id);
    void prepare_failed(const QString& id, tidystick::DriveError error);
    void renamed(const QString& id);
    void rename_failed(const QString& id, tidystick::DriveError error);
};

// The computer's own, through UDisks.
class SystemDrives : public DriveSource {
    Q_OBJECT

public:
    explicit SystemDrives(DriveSources sources = {}, QObject* parent = nullptr);

    [[nodiscard]] QList<Drive> list() const override { return m_drives.list(); }
    [[nodiscard]] DriveService service() const override { return m_drives.service(); }
    [[nodiscard]] std::optional<DriveDetails> details(const QString& id) const override { return m_drives.details(id); }
    void refresh() override { m_drives.refresh(); }
    void mount(const QString& id) override { m_drives.mount(id); }
    void eject(const QString& id) override { m_drives.eject(id); }
    void prepare(const Drive& seen, const Preparation& preparation) override { m_drives.prepare(seen, preparation); }
    void rename(const Drive& seen, const QString& label) override { m_drives.rename(seen, label); }

private:
    Drives m_drives;
};

} // namespace tidystick
