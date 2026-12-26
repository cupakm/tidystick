// SPDX-FileCopyrightText: 2026 Marek Cupak
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>

namespace tidystick {

// The setting of one locale category as POSIX defines it: LC_ALL when it is not empty, else the category's own
// variable (LC_COLLATE, LC_MESSAGES) when it is not empty, else LANG; empty when none is set.
[[nodiscard]] QByteArray locale_setting(const QByteArray& lc_all, const QByteArray& category, const QByteArray& lang);

// Whether a setting names the C locale (POSIX is its other name, C.UTF-8 and the like its codeset forms, and no setting
// at all means it): bytes, no translation.
[[nodiscard]] bool is_c_locale(const QByteArray& setting);

} // namespace tidystick
